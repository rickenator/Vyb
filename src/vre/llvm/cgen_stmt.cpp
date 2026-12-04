// SPDX-License-Identifier: Apache-2.0

#include <vyb/parser/ast.hpp>
#include <set>
#include <cstdlib>
#include "vyb/vre/llvm/codegen.hpp"
#include "vyb/vre/llvm/cgen_internal.hpp"
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/IR/Verifier.h> // For llvm::verifyFunction

namespace vyb {

// --- Statements ---

// Collect the names of owning bindings whose value is read as a whole value in
// `expr` and therefore flows out to the caller as the return value. Ownership of
// these bindings transfers to the caller, so their cleanup must be suppressed.
// Only whole-value positions are traversed (bare identifiers and select arms);
// call and member-access arguments are excluded because those reads do not
// transfer a local binding (Vec arguments are deep-copied, and member results
// are owned by their base object).
static void collectReturnTransferNames(ast::Expression* expr,
                                       std::set<std::string>& out) {
    if (!expr) return;
    if (auto* ident = dynamic_cast<ast::Identifier*>(expr)) {
        out.insert(ident->name);
        return;
    }
    if (auto* sel = dynamic_cast<ast::SelectExpression*>(expr)) {
        for (const auto& arm : sel->cases) {
            collectReturnTransferNames(arm.second.get(), out);
        }
    }
    // A struct literal does NOT consume its field values: since the ObjectLiteral
    // store copies/retains owned fields (deep-copying a Vec, retaining a String /
    // our / mild reference, deep-copying a nested owned struct), the returned
    // object owns data independent of the source binding. So a bare owning
    // variable used as an initializer stays owned by its local binding and is
    // cleaned up normally here, rather than flowing out with the returned object.
    if (auto* ctor = dynamic_cast<ast::ConstructionExpression*>(expr)) {
        for (const auto& arg : ctor->arguments) {
            collectReturnTransferNames(arg.get(), out);
        }
        return;
    }
}

void LLVMCodegen::visit(vyb::ast::BlockStatement* node) {
    // Save the current namedValues for block scoping
    auto oldNamedValues = namedValues;

    // Record the depth before this block adds its scope so we can restore
    // exactly what the block introduces, never touching caller scopes.
    size_t parentDepth = scopeStack.size();

    // Enter new scope for ownership tracking
    enterScope();

    
    for (size_t i = 0; i < node->body.size(); ++i) {
        const auto& stmt = node->body[i];
        if (stmt) {
            // Point the debug info at this statement's own Vyb source line before
            // generating it, so the emitted line table maps instructions to the source
            // the user wrote. Without this, only a handful of nodes carried a
            // location and `break <file>.vyb:<line>` resolved to the enclosing
            // function header instead of the statement (#390). Visitors that set a
            // more precise location still win, since they run after this.
            setDebugLocation(stmt->loc);

            stmt->accept(*this);
        }
        if (builder->GetInsertBlock() && builder->GetInsertBlock()->getTerminator()) {
            // If the block has been terminated (e.g., by a return), stop processing.
            // This can happen if a code path definitely returns.
            // However, subsequent statements might be part of a different path if there was a branch.
            // For a simple sequential block, this is fine.
            // More robust handling might involve checking if the current insert point is reachable.
            break;
        }
    }

    // Always exit scope and cleanup variables, but check if block is terminated
    // If block is terminated (e.g., by return), cleanup must happen before termination.
    // On a returning path the ReturnStatement already ran exitScope() on this
    // block's scope, so here we only restore up to parentDepth. Otherwise that
    // exitScope() plus this block's cleanup would double-pop into caller scopes,
    // silently dropping outer scopes after e.g. two `if { return }` blocks.
    if (builder->GetInsertBlock() && builder->GetInsertBlock()->getTerminator()) {
        // Block is terminated - can't insert cleanup code here.
        // Cleanup already happened on the returning path (see ReturnStatement).
        while (scopeStack.size() > parentDepth) {
            scopeStack.pop_back();
        }
    } else {
        // Block not terminated - safe to insert cleanup code
        exitScope();
    }

    // Restore namedValues to outer scope
    namedValues = std::move(oldNamedValues);
}

void LLVMCodegen::emitDeferredStatementsForCurrentFunction() {
    if (!m_deferStack.empty() && !m_deferStack.back().empty()) {
        auto& defers = m_deferStack.back();
        for (auto it = defers.rbegin(); it != defers.rend(); ++it) {
            if (*it) (*it)->accept(*this);
        }
    }
}

void LLVMCodegen::emitPropagatingErrorReturn(llvm::Value* errorPtr) {
    if (!currentFunction || ((!currentFunctionAST || !nodeNeedsErrorReturn(currentFunctionAST)) && !m_currentFunctionFailable)) {
        return;
    }

    emitDeferredStatementsForCurrentFunction();

    llvm::StructType* returnStructType = llvm::cast<llvm::StructType>(currentFunction->getReturnType());
    llvm::Value* resultStruct = llvm::UndefValue::get(returnStructType);
    llvm::Type* valueType = returnStructType->getElementType(0);
    llvm::Value* dummyValue = llvm::UndefValue::get(valueType);
    resultStruct = builder->CreateInsertValue(resultStruct, dummyValue, {0}, "error.dummy");

    llvm::Type* errorFieldTy = returnStructType->getElementType(1);
    llvm::Value* castError = errorPtr;
    if (castError && castError->getType() != errorFieldTy) {
        castError = builder->CreateBitCast(castError, errorFieldTy, "error.cast");
    }
    resultStruct = builder->CreateInsertValue(resultStruct, castError, {1}, "error.ptr");
    builder->CreateRet(resultStruct);
}

// Names whose bindings must stay alive because the return expression hands
// their data to the caller: direct identifiers (moved) and member-expression
// bases (the returned view borrows their storage).
static void collectReturnMoveNames(ast::Expression* expr, std::set<std::string>& out) {
    if (!expr) return;
    if (auto* ident = dynamic_cast<ast::Identifier*>(expr)) {
        out.insert(ident->name);
        return;
    }
    if (auto* sel = dynamic_cast<ast::SelectExpression*>(expr)) {
        for (const auto& arm : sel->cases) collectReturnMoveNames(arm.second.get(), out);
        return;
    }
    if (auto* mem = dynamic_cast<ast::MemberExpression*>(expr)) {
        if (mem->object) collectReturnMoveNames(mem->object.get(), out);
    }
}

void LLVMCodegen::visit(vyb::ast::ReturnStatement *node) {
    // Return-path scope cleanup. The enclosing blocks' exits take the
    // terminated path (pop WITHOUT cleanup) whenever this return terminates
    // their insert block, and the exitToFunctionBaseline() in the tail below
    // then finds the scopes already popped empty — so without the cleanup
    // HERE, every binding owned by the returning scopes strands its heap data
    // until program exit. Measured: the match-scrutinee temps leaked
    // json_parse's entire JsonDoc per call (~5,930 strings per st_open; the
    // 45-layer GLM prefill's registry grew to 33M live strings / 64M table
    // slots — the resolve-depth drift).
    // Ownership flowing OUT with the return stays alive: a direct identifier
    // return moves its binding (excluded); a select's moved arms and member
    // reads borrow their storage (their bases are excluded via
    // collectReturnMoveNames). Struct literals and calls produce independent
    // data (the literal retains/copies its fields), so their source bindings
    // clean up normally.
    std::set<std::string> keepAlive;
    if (node->argument) {
        collectReturnMoveNames(node->argument.get(), keepAlive);
    }
    // Emit deferred statements (LIFO) before returning
    emitDeferredStatementsForCurrentFunction();
    // Inside a lambda body, this is an exit: flush mutable-capture snapshots back
    // into the storage they were captured from (no-op outside a lambda). Done
    // before the argument as well as after it, so a bare `return` and a mutation
    // performed by the argument expression are both covered.
    flushPendingCaptures();
    if (node->argument) {
        // Codegen the argument expression. The result will be in m_currentLLVMValue.
        node->argument->accept(*this);
        llvm::Value *returnValue = m_currentLLVMValue;
        // Inside a lambda body, this is an exit: flush mutable-capture snapshots
        // back into the storage they were captured from (no-op elsewhere).
        flushPendingCaptures();

        // Surgical scope cleanup: free ONLY the match-scrutinee temps on the
        // return path (the resolve-depth drift's actual source). main() is
        // exempt (its serialization/exit tail reads the returned storage).
        //
        // CRITICAL: this must NOT pop the compile-time scopeStack and must
        // NOT clear the vars' cleanup flags. Codegen CONTINUES after a
        // return inside a match arm / conditional (the other arms, the join
        // blocks) — popping the stack left those paths registering variables
        // with "No active scope" and their cleanups never emitted (the
        // __recv_struct_tmp failures: btreemap's `bt.get(10) else "?"`
        // returned garbage from test_collections_btreemap onward). Restoring
        // needsCleanup lets every OTHER exit path emit its own free, so each
        // path frees exactly once. The blanket all-vars form double-freed the
        // closure escape tests (their bindings have return-visible borrow
        // shapes collectReturnMoveNames does not cover).
        const bool isMainReturn = currentFunction && currentFunction->getName() == "main";
        if (!isMainReturn) for (size_t si = scopeStack.size(); si-- > 1; ) {
            auto& scopeVars = scopeStack[si];
            for (auto& var : scopeVars) {
                if (var.name != "__match_tmp" || !var.needsCleanup) continue;
                cleanupVariable(var);
                var.needsCleanup = true;  // restored: sibling codegen paths still clean up
            }
        }
        if (returnValue) {
            // Debug output to see what we're returning
            VYB_CDBG << "DEBUG: ReturnStatement - Type: " << getTypeName(returnValue->getType())
                << ", Function Return Type: " << (currentFunction ? getTypeName(currentFunction->getReturnType()) : "null") << std::endl;
            
            // A `main()` whose return argument is a lit(...) call must emit its
            // already-serialized raw JSON verbatim (no escaping, no quotes). Record
            // it here so the JIT runner and standalone wrapper can choose
            // raw-passthrough instead of JSON-escaping the returned String.
            if (currentFunction && currentFunction->getName() == "main" &&
                    isLitIntrinsicCall(node->argument.get())) {
                m_mainReturnIsLitRaw = true;
            }
            

            // Auto-serialize main() return values when the return type was changed to void.
            // m_mainAutoSerializeOrigRetType is set in cgen_decl.cpp for Bool, Float, and
            // multi-value struct returns from main (Int and Void remain unchanged).
            if (m_mainAutoSerializeOrigRetType && currentFunction &&
                    currentFunction->getName() == "main" &&
                    !isLitIntrinsicCall(node->argument.get())) {
                // Helper: get or declare a simple function (char* → char* or T → char*)
                auto getOrDeclFunc = [&](const std::string& name, llvm::FunctionType* ft) -> llvm::Function* {
                    llvm::Function* f = module->getFunction(name);
                    if (!f) f = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, module.get());
                    return f;
                };
                // Helper: get __vyb_string_concat(char*, char*) -> char*
                auto getConcatFn = [&]() -> llvm::Function* {
                    llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int8PtrType, int8PtrType}, false);
                    return getOrDeclFunc("__vyb_string_concat", ft);
                };
                // Helper: serialize one LLVM value to a JSON char* string
                auto serializeOne = [&](llvm::Value* val, llvm::Type* t) -> llvm::Value* {
                    if (!val || !t) {
                        
                        return builder->CreateGlobalStringPtr("null");
                    }
                    if (t->isIntegerTy(1)) {
                        // Bool → "true" or "false"
                        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                        return builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {val}, "bool.json");
                    } else if (t->isIntegerTy()) {
                        // Int → number string
                        llvm::Value* v64 = builder->CreateSExtOrTrunc(val, int64Type, "to.i64");
                        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                        return builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {v64}, "int.json");
                    } else if (t->isFloatTy() || t->isDoubleTy()) {
                        // Float → number string
                        llvm::Value* vdbl = t->isFloatTy()
                            ? builder->CreateFPExt(val, doubleType, "to.dbl") : val;
                        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                        return builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {vdbl}, "float.json");
                    } else if (t->isStructTy()) {
                        // Check for Vyb String struct { ptr, i64 } → JSON-quoted string
                        auto* st = llvm::cast<llvm::StructType>(t);
                        if (st->getNumElements() == 2 &&
                                st->getElementType(0)->isPointerTy() &&
                                st->getElementType(1)->isIntegerTy(64)) {
                            llvm::Value* strPtr = builder->CreateExtractValue(val, 0, "str.ptr");
                            llvm::Function* esc = getOrDeclFunc(
                                "__vyb_json_escape_string",
                                llvm::FunctionType::get(int8PtrType, {int8PtrType}, false));
                            return builder->CreateCall(esc, {strPtr}, "str.json");
                        }
                    }
                    VYB_CDBG << "DEBUG: serializeOne - unsupported type: " << getTypeName(t)
                              << ", emitting JSON null" << std::endl;
                    return builder->CreateGlobalStringPtr("null");
                };

                llvm::Type* origType = m_mainAutoSerializeOrigRetType;
                llvm::Value* jsonStr = nullptr;

                // For Int types, serialize directly without array handling
                if (origType->isIntegerTy() && !llvm::isa<llvm::ArrayType>(returnValue->getType())) {
                    jsonStr = serializeOne(returnValue, origType);
                } else {
                    // Handle array literal returns in auto-serialization path
                // Handle both ConstantArray/ConstantDataArray values and pointers to arrays
                llvm::ArrayType* arrType = nullptr;
                bool isConstantDataArray = llvm::isa<llvm::ConstantDataArray>(returnValue);
                bool isConstantArray = llvm::isa<llvm::ConstantArray>(returnValue);
                (void)isConstantDataArray; // suppress unused warning
                bool isPtrToArray = false;
                if (isConstantDataArray || isConstantArray) {
                    arrType = llvm::cast<llvm::ArrayType>(returnValue->getType());
                } else if (llvm::isa<llvm::PointerType>(returnValue->getType())) {
                    // Pointer to array: get the pointee type
                    if (auto* ptrTy = llvm::dyn_cast<llvm::PointerType>(returnValue->getType())) {
                        if (auto* pt = llvm::dyn_cast<llvm::ArrayType>(ptrTy->getContainedType(0))) {
                            arrType = pt;
                            isPtrToArray = true;
                        }
                    }
                }
                if (arrType && (llvm::isa<llvm::ConstantArray>(returnValue) || llvm::isa<llvm::ConstantDataArray>(returnValue) || isPtrToArray)) {
                    unsigned elemCount = arrType->getNumElements();
                    llvm::Type* elemType = arrType->getElementType();
                    llvm::Function* concat = getConcatFn();
                    jsonStr = builder->CreateGlobalStringPtr("[");
                    for (unsigned i = 0; i < elemCount; i++) {
                        llvm::Value* elemJson = nullptr;
                        
                        if (isConstantDataArray) {
                            // ConstantDataArray: use getElementAsAPInt for integer elements
                            auto* cda = llvm::cast<llvm::ConstantDataArray>(returnValue);
                            llvm::APInt apVal = cda->getElementAsAPInt(i);
                            llvm::Value* elemVal = llvm::ConstantInt::get(elemType, apVal);
                            if (elemType->isIntegerTy(1)) {
                                llvm::Value* boolVal = builder->CreateICmpNE(elemVal, llvm::ConstantInt::get(int1Type, 0));
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {boolVal});
                            } else if (elemType->isIntegerTy()) {
                                llvm::Value* i64Val = llvm::ConstantInt::get(int64Type, apVal.zext(64));
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {i64Val});
                            } else if (elemType->isFloatTy() || elemType->isDoubleTy()) {
                                llvm::Value* dblVal = elemType->isFloatTy()
                                    ? builder->CreateFPExt(elemVal, doubleType, "arr_elem.dbl") : elemVal;
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {dblVal});
                            } else {
                                elemJson = builder->CreateGlobalStringPtr("null");
                            }
                        } else if (isConstantArray) {
                            // ConstantArray: use getOperand directly
                            llvm::Constant* elemConst = llvm::cast<llvm::ConstantArray>(returnValue)->getOperand(i);
                            if (elemType->isIntegerTy(1)) {
                                llvm::Value* boolVal = builder->CreateICmpNE(elemConst, llvm::ConstantInt::get(int1Type, 0));
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {boolVal});
                            } else if (elemType->isIntegerTy()) {
                                llvm::Value* i64Val = nullptr;
                                if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(elemConst)) {
                                    i64Val = llvm::ConstantInt::get(int64Type, ci->getValue().zext(64));
                                } else if (elemConst->getType()->isIntegerTy()) {
                                    i64Val = builder->CreateSExtOrTrunc(elemConst, int64Type, "arr_elem.i64");
                                }
                                if (!i64Val) i64Val = llvm::ConstantInt::get(int64Type, 0);
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {i64Val});
                            } else if (elemType->isFloatTy() || elemType->isDoubleTy()) {
                                llvm::Value* dblVal = elemType->isFloatTy() 
                                    ? builder->CreateFPExt(elemConst, doubleType, "arr_elem.dbl") : elemConst;
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {dblVal});
                            } else {
                                elemJson = builder->CreateGlobalStringPtr("null");
                            }
                        } else {
                            // Pointer to array: use GEP + Load
                            llvm::Value* idx = builder->getInt32(i);
                            llvm::Value* gep = builder->CreateInBoundsGEP(elemType, returnValue, {idx}, "arr.gep");
                            llvm::Value* elem = builder->CreateLoad(elemType, gep, "arr.load");
                            if (elemType->isIntegerTy(1)) {
                                llvm::Value* boolVal = builder->CreateICmpNE(elem, llvm::ConstantInt::get(int1Type, 0));
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {boolVal});
                            } else if (elemType->isIntegerTy()) {
                                llvm::Value* i64Val = builder->CreateSExtOrTrunc(elem, int64Type, "arr_elem.i64");
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {i64Val});
                            } else if (elemType->isFloatTy() || elemType->isDoubleTy()) {
                                llvm::Value* dblVal = elemType->isFloatTy()
                                    ? builder->CreateFPExt(elem, doubleType, "arr_elem.dbl") : elem;
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                                elemJson = builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {dblVal});
                            } else {
                                elemJson = builder->CreateGlobalStringPtr("null");
                            }
                        }
                        
                        if (i > 0) {
                            llvm::Value* sep = builder->CreateGlobalStringPtr(", ");
                            jsonStr = builder->CreateCall(concat, {jsonStr, sep});
                        }
                        jsonStr = builder->CreateCall(concat, {jsonStr, elemJson});
                    }
                    llvm::Value* close = builder->CreateGlobalStringPtr("]");
                    jsonStr = builder->CreateCall(concat, {jsonStr, close});
                } else if (llvm::isa<llvm::ArrayType>(returnValue->getType())) {
                    // Loaded array value (not constant, not pointer) — store to temp alloca then GEP
                    auto* arrType = llvm::cast<llvm::ArrayType>(returnValue->getType());
                    unsigned elemCount = arrType->getNumElements();
                    llvm::Type* elemType = arrType->getElementType();
                    llvm::Function* concat = getConcatFn();
                    llvm::Value* arrAlloca = builder->CreateAlloca(arrType, nullptr, "arr_temp");
                    builder->CreateStore(returnValue, arrAlloca);
                    jsonStr = builder->CreateGlobalStringPtr("[");
                    for (unsigned i = 0; i < elemCount; i++) {
                        llvm::Value* idx0 = builder->getInt32(0);
                        llvm::Value* idx1 = builder->getInt32(i);
                        llvm::Value* gep = builder->CreateInBoundsGEP(arrType, arrAlloca, {idx0, idx1}, "arr.gep");
                        llvm::Value* elem = builder->CreateLoad(elemType, gep, "arr.load");
                        llvm::Value* elemJson = nullptr;
                        if (elemType->isIntegerTy(1)) {
                            llvm::Value* boolVal = builder->CreateICmpNE(elem, llvm::ConstantInt::get(int1Type, 0));
                            llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                            elemJson = builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {boolVal});
                        } else if (elemType->isIntegerTy()) {
                            llvm::Value* i64Val = builder->CreateSExtOrTrunc(elem, int64Type, "arr_elem.i64");
                            llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                            elemJson = builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {i64Val});
                        } else if (elemType->isFloatTy() || elemType->isDoubleTy()) {
                            llvm::Value* dblVal = elemType->isFloatTy()
                                ? builder->CreateFPExt(elem, doubleType, "arr_elem.dbl") : elem;
                            llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                            elemJson = builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {dblVal});
                        } else {
                            elemJson = builder->CreateGlobalStringPtr("null");
                        }
                        if (i > 0) jsonStr = builder->CreateCall(concat, {jsonStr, builder->CreateGlobalStringPtr(", ")});
                        jsonStr = builder->CreateCall(concat, {jsonStr, elemJson});
                    }
                    jsonStr = builder->CreateCall(concat, {jsonStr, builder->CreateGlobalStringPtr("]")});
                } else if (llvm::isa<llvm::PointerType>(returnValue->getType())) {
                    // Fallback: pointer to unknown type — try to load and serialize
                    llvm::Function* concat = getConcatFn();
                    jsonStr = builder->CreateGlobalStringPtr("[");
                    if (origType->isIntegerTy()) {
                        llvm::Value* loaded = builder->CreateLoad(origType, returnValue, "arr.load");
                        jsonStr = serializeOne(loaded, origType);
                    } else if (origType->isFloatTy() || origType->isDoubleTy()) {
                        llvm::Type* loadType = origType->isFloatTy() ? llvm::Type::getFloatTy(*context) : doubleType;
                        llvm::Value* loaded = builder->CreateLoad(loadType, returnValue, "arr.load");
                        jsonStr = serializeOne(loaded, origType);
                    } else if (origType->isStructTy()) {
                        llvm::Value* loaded = builder->CreateLoad(origType, returnValue, "struct.load");
                        auto* st = llvm::cast<llvm::StructType>(origType);
                        unsigned numElems = st->getNumElements();
                        jsonStr = builder->CreateGlobalStringPtr("[");
                        for (unsigned j = 0; j < numElems; j++) {
                            llvm::Value* elem = builder->CreateExtractValue(loaded, {j}, "elem" + std::to_string(j));
                            llvm::Value* elemJson = serializeOne(elem, st->getElementType(j));
                            if (j > 0) jsonStr = builder->CreateCall(concat, {jsonStr, builder->CreateGlobalStringPtr(", ")});
                            jsonStr = builder->CreateCall(concat, {jsonStr, elemJson});
                        }
                        jsonStr = builder->CreateCall(concat, {jsonStr, builder->CreateGlobalStringPtr("]")});
                    } else {
                        jsonStr = builder->CreateGlobalStringPtr("null");
                    }
                } else if (!origType->isStructTy()) {
                    // Single primitive value (Bool or Float)
                    jsonStr = serializeOne(returnValue, origType);
                } else {
                    // A struct return is either a *named user struct* (e.g.
                    // `main()<Spec>`) or an anonymous multi-value tuple (e.g.
                    // `main() -> (Int, String)`). Named structs should serialize
                    // as a proper JSON **object** with the struct's own field
                    // names (and Vec/nested fields intact) by routing through the
                    // metadata-driven serializer that `struct.to_string()` uses —
                    // the previous positional-array emission dropped field names
                    // AND fell back to `null` for any Vec field (issue #182).
                    // Anonymous tuples have no field names to emit, so they keep
                    // the positional-array form. `monomorphizedStructs` holds only
                    // named user structs, which is exactly how we tell them apart.
                    bool namedUserStruct = false;
                    if (currentFunctionAST && currentFunctionAST->returnTypeNode) {
                        namedUserStruct = monomorphizedStructs.count(
                            currentFunctionAST->returnTypeNode->toString()) > 0;
                    }
                    // #375: a `Vec<T>` return is an LLVM struct { ptr, len, cap }, not a
                    // named user struct and not a tuple -- walking it positionally
                    // produced `[null, 2, 4]`. Serialize its elements as a JSON array.
                    const vyb::ast::TypeNode* retAst = nullptr;
                    std::shared_ptr<vyb::ast::TypeNode> retAstHolder;
                    if (node->argument) {
                        retAstHolder = typeOfNode(node->argument.get());
                        if (retAstHolder) retAst = retAstHolder.get();
                    }
                    if (!retAst && currentFunctionAST && currentFunctionAST->returnTypeNode) {
                        retAst = currentFunctionAST->returnTypeNode.get();
                    }
                    if (retAst && isVecTypeNode(retAst) && isVecStructType(origType)) {
                        jsonStr = serializeMainReturnJson(returnValue, retAst, origType, node->loc);
                        if (!jsonStr) jsonStr = builder->CreateGlobalStringPtr("null");
                    } else if (namedUserStruct) {
                        // generateToStringCall returns a Vyb String struct
                        // { char*, i64 }; extract the data pointer to feed the
                        // already-registered buffer into the println path below.
                        llvm::Value* serializedStruct = generateToStringCall(
                            returnValue, origType,
                            currentFunctionAST->returnTypeNode.get(), node->loc);
                        if (serializedStruct && serializedStruct->getType()->isStructTy()) {
                            jsonStr = builder->CreateExtractValue(serializedStruct, 0,
                                                                  "struct.json.data");
                        } else {
                            jsonStr = builder->CreateGlobalStringPtr("null");
                        }
                    } else {
                        // Anonymous multi-value tuple: JSON array by position.
                        auto* st = llvm::cast<llvm::StructType>(origType);
                        unsigned numElems = st->getNumElements();
                        llvm::Function* concat = getConcatFn();
                        jsonStr = builder->CreateGlobalStringPtr("[");
                        for (unsigned i = 0; i < numElems; i++) {
                            llvm::Value* elem;
                            if (returnValue->getType()->isStructTy()) {
                                elem = builder->CreateExtractValue(returnValue, {i}, "elem" + std::to_string(i));
                            } else {
                                elem = i == 0 ? returnValue : llvm::ConstantInt::get(st->getElementType(0), 0);
                            }
                            // Each element's AST type (the tuple's member list) drives the
                            // shape: a Vec or struct element serializes as real JSON
                            // instead of the positional `null` fallback (#375).
                            const vyb::ast::TypeNode* elemAst = nullptr;
                            if (retAst) {
                                if (auto* tt = dynamic_cast<const vyb::ast::TupleTypeNode*>(retAst)) {
                                    if (i < tt->memberTypes.size() && tt->memberTypes[i]) {
                                        elemAst = tt->memberTypes[i].get();
                                    }
                                }
                            }
                            llvm::Value* elemJson = elemAst
                                ? serializeMainReturnJson(elem, elemAst, st->getElementType(i), node->loc)
                                : serializeOne(elem, st->getElementType(i));
                            if (!elemJson) elemJson = builder->CreateGlobalStringPtr("null");
                            if (i > 0) {
                                llvm::Value* sep = builder->CreateGlobalStringPtr(", ");
                                jsonStr = builder->CreateCall(concat, {jsonStr, sep}, "arr.sep");
                            }
                            jsonStr = builder->CreateCall(concat, {jsonStr, elemJson}, "arr.elem");
                        }
                        llvm::Value* close = builder->CreateGlobalStringPtr("]");
                        jsonStr = builder->CreateCall(concat, {jsonStr, close}, "arr.close");
                    }
                }
                }

                // Print the JSON output
                llvm::Function* printlnFunc = getVybPrintlnFunction();
                if (jsonStr) builder->CreateCall(printlnFunc, {jsonStr});

                // An Int main() return is also the process exit status: store it in
                // the exported __vyb_main_exit_status, which the JIT runner reads after
                // main returns (the OS keeps the low 8 bits, as with C's exit()).
                // Bool, Float, String and multi-value returns still exit 0.
                if (m_mainAutoSerializeOrigRetType->isIntegerTy() &&
                        !m_mainAutoSerializeOrigRetType->isIntegerTy(1) &&
                        returnValue->getType()->isIntegerTy()) {
                    llvm::GlobalVariable* exitGv = module->getNamedGlobal("__vyb_main_exit_status");
                    if (!exitGv) {
                        exitGv = new llvm::GlobalVariable(*module, int64Type, false,
                            llvm::GlobalValue::ExternalLinkage,
                            llvm::ConstantInt::get(int64Type, 0), "__vyb_main_exit_status");
                    }
                    builder->CreateStore(
                        builder->CreateSExtOrTrunc(returnValue, int64Type, "exit.status"), exitGv);
                }

                // A struct main()-return was auto-serialized above. The returned
                // struct's OWNED fields (Vec<String>/String buffers) are dead after
                // emission, but the struct is the *return value*, not a local
                // binding, so exitToFunctionBaseline()'s scope teardown can't reach
                // them -- reclaim them here or they leak (#192; test_struct_main_return_json
                // leaked the returned Spec.packages Vec<String> buffer).
                if (m_mainAutoSerializeOrigRetType &&
                    m_mainAutoSerializeOrigRetType->isStructTy() &&
                    node->argument && typeOfNode(node->argument) &&
                    returnValue) {
                    const vyb::ast::TypeNode* retAst = typeOfNode(node->argument).get();
                    if (isKnownStructTypeNode(retAst) && structTypeHasOwnedFields(retAst)) {
                        auto* st = llvm::dyn_cast<llvm::StructType>(
                            m_mainAutoSerializeOrigRetType);
                        if (st) {
                            llvm::Value* specPtr = returnValue;
                            if (returnValue->getType()->isStructTy()) {
                                specPtr = builder->CreateAlloca(st, nullptr, "mainret.spec");
                                builder->CreateStore(returnValue, specPtr);
                            } else if (!returnValue->getType()->isPointerTy()) {
                                specPtr = nullptr;
                            }
                            if (specPtr) {
                                std::set<std::string> visited;
                                reclaimStructOwnedFieldsAt(specPtr, retAst, st, visited);
                            }
                        }
                    }
                }

                // Clean up the function's scopes and pop call frame, then return void.
                // The standalone-executable path wraps this function (see
                // finalizeStandaloneExecutable in main.cpp) so the process still exits 0
                // even though the generated `main` here is lowered to a void signature.
                exitToFunctionBaseline();
                generatePopFrameCall();
                builder->CreateRetVoid();
            } else {
                // Not in main function (or plain Int/Void main) - normal return
                VYB_CDBG << "DEBUG: Return value type: " << getTypeName(returnValue->getType())
                          << ", Function return type: " << getTypeName(currentFunction->getReturnType()) << std::endl;

                // CRITICAL: Phase 2 wrapping must happen BEFORE type checking
                // If this is a failable function, we need to wrap the return value
                // in {T, ptr} BEFORE checking type compatibility
                if ((currentFunctionAST && nodeNeedsErrorReturn(currentFunctionAST)) || m_currentFunctionFailable) {
                    

                    // Create null pointer for error (success case)
                    llvm::Value* nullErrorPtr = llvm::ConstantPointerNull::get(
                        llvm::PointerType::get(*context, 0));

                    // Create the {value, error} struct
                    llvm::StructType* returnStructType = llvm::cast<llvm::StructType>(
                        currentFunction->getReturnType());
                    llvm::Value* resultStruct = llvm::UndefValue::get(returnStructType);
                    resultStruct = builder->CreateInsertValue(resultStruct, returnValue, {0}, "result.value");
                    resultStruct = builder->CreateInsertValue(resultStruct, nullErrorPtr, {1}, "result.error");

                    returnValue = resultStruct;
                    
                }

                // Now check type compatibility (after wrapping if needed)
                if (returnValue->getType() != currentFunction->getReturnType()) {
                    // Special case: returning a single element tuple (Tuple<T>)
                    // If function returns a struct and we have a scalar, wrap it in a struct
                    if (llvm::StructType* structRetType = llvm::dyn_cast<llvm::StructType>(currentFunction->getReturnType())) {
                        if (structRetType->getNumElements() == 1 &&
                            !returnValue->getType()->isStructTy() &&
                            structRetType->getElementType(0) == returnValue->getType()) {
                            

                            // Create a single-element struct
                            llvm::Value* tupleStruct = llvm::UndefValue::get(structRetType);
                            returnValue = builder->CreateInsertValue(tupleStruct, returnValue, {0}, "tuple_wrap");

                            
                        } else {
                            // Try normal cast
                            llvm::Value* castedValue = tryCast(returnValue, currentFunction->getReturnType(), node->loc);
                            if (castedValue) {
                                
                                returnValue = castedValue;
                            } else {
                                // For member expressions (e.g., p.x) load the value if needed
                                if (returnValue->getType()->isPointerTy() &&
                                    !currentFunction->getReturnType()->isPointerTy()) {
                                    

                                    // For loading, we need to know the element type
                                    llvm::Type* elementType = nullptr;
                                    if (llvm::AllocaInst* allocaInst = llvm::dyn_cast<llvm::AllocaInst>(returnValue)) {
                                        elementType = allocaInst->getAllocatedType();
                                    } else {
                                        // Can't determine element type safely, use function return type
                                        elementType = currentFunction->getReturnType();
                                    }

                                    returnValue = builder->CreateLoad(elementType, returnValue, "member_load");
                                    
                                }
                            }
                        }
                    } else {
                        // Not a struct return type, try normal cast
                        llvm::Value* castedValue = tryCast(returnValue, currentFunction->getReturnType(), node->loc);
                        if (castedValue) {
                            
                            returnValue = castedValue;
                        } else {
                            // For member expressions (e.g., p.x) load the value if needed
                            if (returnValue->getType()->isPointerTy() &&
                                !currentFunction->getReturnType()->isPointerTy()) {
                                

                                // For loading, we need to know the element type
                                llvm::Type* elementType = nullptr;
                                if (llvm::AllocaInst* allocaInst = llvm::dyn_cast<llvm::AllocaInst>(returnValue)) {
                                    elementType = allocaInst->getAllocatedType();
                                } else {
                                    // Can't determine element type safely, use function return type
                                    elementType = currentFunction->getReturnType();
                                }

                                returnValue = builder->CreateLoad(elementType, returnValue, "member_load");
                                
                            }
                        }
                    }
                }

                // A closure flowing out of this function takes an owned reference that
                // the caller's storage will hand off to: retain the env so it survives
                // this frame's scope cleanup (which still releases the source binding
                // normally) and stays alive for the caller to take over.
                bool fnReturn = currentFunctionAST && isFnTypeNode(currentFunctionAST->returnTypeNode.get());
                // Lambda bodies compile with currentFunctionAST pointing at the
                // enclosing declaration (or null), so the AST check alone misses a
                // lambda that returns a closure. Fall back on the LLVM function's
                // return type: when it is itself a closure struct, the value being
                // returned is being handed to the caller and must be retained.
                bool lambdaFnReturn = currentFunction &&
                    returnValue && isClosureStructType(returnValue->getType()) &&
                    isClosureStructType(currentFunction->getReturnType());
                if (returnValue && isClosureStructType(returnValue->getType()) &&
                    (fnReturn || lambdaFnReturn)) {
                    retainClosureValue(returnValue);
                }

                // A String flowing out: if it is a freshly-created transfer the
                // single owned reference is handed to the caller as-is; if it is a
                // borrow (e.g. returning a local binding), retain (+1) so the value
                // survives this frame's scope cleanup, which still releases that
                // binding normally — the net is one owned reference for the caller.
                if (currentFunctionAST && returnValue && isVybStringStructType(returnValue->getType())) {
                    bool ownedTransfer = node->argument != nullptr &&
                                         exprIsStringTransfer(node->argument.get());
                    if (!ownedTransfer) {
                        emitStrSiteMarker(7);
                        retainStringValue(returnValue);
                        VYB_CDBG << "DEBUG: String return retained a borrowed buffer" << std::endl;
                    }
                }

                // Returning a standalone `my<Struct>` that the function only borrows
                // (a `my` parameter's payload is owned by the caller, not the callee)
                // hands the caller's own pointer back, so the caller would free it
                // twice (its binding and the returned value). Deep-copy the payload
                // so the returned value is an independent owner, and leave the
                // caller's original to its own binding.
                if (node->argument) {
                    if (auto* retIdent = dynamic_cast<ast::Identifier*>(node->argument.get())) {
                        const ScopeVariable* rv = nullptr;
                        for (auto sit = scopeStack.rbegin(); sit != scopeStack.rend() && !rv; ++sit) {
                            for (const auto& sv : *sit) {
                                if (sv.name == retIdent->name) { rv = &sv; break; }
                            }
                        }
                        if (rv && rv->ownership == ast::OwnershipKind::MY && !rv->needsCleanup &&
                            rv->type && rv->type->isPointerTy()) {
                            auto astIt = valueTypeMap.find(rv->allocaInst);
                            if (astIt != valueTypeMap.end() && astIt->second &&
                                isMyOwnedStructTypeNode(astIt->second.get())) {
                                if (const vyb::ast::TypeNode* pAst = myPointeeOf(astIt->second.get())) {
                                    if (llvm::Type* pT = codegenType(const_cast<vyb::ast::TypeNode*>(pAst))) {
                                        if (auto* pStruct = llvm::dyn_cast<llvm::StructType>(pT)) {
                                            returnValue = deepCopyMyStruct(returnValue, pAst, pStruct);
                                            VYB_CDBG << "DEBUG: returned borrowed my<Struct> param '"
                                                      << retIdent->name
                                                      << "' deep-copied for caller" << std::endl;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                // IMPORTANT: Clean up the function's scopes before returning so the
                // cleanup happens (and the last cleanup leaves the insert point in a
                // terminator-free block) before the terminator is emitted. A return
                // deep inside nested blocks (e.g. `while { if { return } }`) must
                // pop every scope this function introduced, not just the innermost.
                if (!scopeStack.empty()) {
                    // A branch-taking return (`select`/`match`) may hand one of
                    // several owning locals to the caller, but which one is chosen
                    // at runtime. Name-based suppression would leak the non-selected
                    // arms. For a Vec-returning branch we deep-copy the selected
                    // value into an independent buffer and let the ordinary scope
                    // cleanup free every local binding instead.
                    bool returnValueCopied = false;
                    ast::Expression* retExpr = node->argument.get();
                    bool branchReturn = retExpr &&
                        (dynamic_cast<ast::SelectExpression*>(retExpr) != nullptr ||
                         dynamic_cast<ast::MatchExpression*>(retExpr) != nullptr);
                    // #412: a member read carries the same aliasing hazard as a branch.
                    // An owned field read out of a binding this frame cleans up -- most
                    // visibly a by-value struct parameter, whose deep copy the callee
                    // frees at exit -- is returned as the field's `{ ptr, size, cap }` by
                    // value, so the callee's cleanup and the caller's new binding hold the
                    // same heap buffer and free it twice (deterministic double free, found
                    // by VybForge). Deep-copy the returned Vec so the returned value is an
                    // independent owner, exactly as the select/match case below does; the
                    // transfer-name scan is skipped for the same reason (the base binding
                    // is cleaned up normally).
                    bool memberReturn = retExpr &&
                        dynamic_cast<ast::MemberExpression*>(retExpr) != nullptr;
                    if ((branchReturn || memberReturn) && returnValue &&
                        isVecStructType(returnValue->getType()) &&
                        currentFunctionAST && currentFunctionAST->returnTypeNode) {
                        const vyb::ast::TypeNode* elemNode = nullptr;
                        if (auto* vt = dynamic_cast<ast::VecType*>(currentFunctionAST->returnTypeNode.get())) {
                            elemNode = vt->elementType.get();
                        } else if (auto* nn = dynamic_cast<ast::TypeName*>(currentFunctionAST->returnTypeNode.get())) {
                            if (nn->identifier && nn->identifier->name == "Vec" && !nn->genericArgs.empty()) {
                                elemNode = nn->genericArgs[0].get();
                            }
                        }
                        if (elemNode) {
                            if (llvm::Type* elemLLVM = codegenType(const_cast<ast::TypeNode*>(elemNode))) {
                                auto* vecTy = llvm::cast<llvm::StructType>(returnValue->getType());
                                returnValue = generateVecDeepCopy(returnValue, elemLLVM, vecTy, elemNode);
                                returnValueCopied = true;
                                VYB_CDBG << "DEBUG: Branch (select/match) Vec return deep-copied for safe cleanup" << std::endl;
                            }
                        }
                    }
                    // A by-value struct result transfers its owned fields. A
                    // field read or a branch selecting local storage cannot
                    // transfer the source binding, so return an independent copy.
                    const ast::TypeNode* returnAst = currentFunctionAST
                        ? currentFunctionAST->returnTypeNode.get() : nullptr;
                    auto* resultStructType = returnValue
                        ? llvm::dyn_cast<llvm::StructType>(returnValue->getType()) : nullptr;
                    if (resultStructType &&
                        isKnownStructTypeNode(returnAst) && structTypeHasOwnedFields(returnAst)) {
                        bool borrowedStruct = branchReturn || memberReturn;
                        if (auto* ident = dynamic_cast<ast::Identifier*>(retExpr)) {
                            const ScopeVariable* binding = nullptr;
                            for (auto scope = scopeStack.rbegin(); scope != scopeStack.rend() && !binding; ++scope) {
                                for (const auto& variable : *scope) {
                                    if (variable.name == ident->name) {
                                        binding = &variable;
                                        break;
                                    }
                                }
                            }
                            borrowedStruct = !binding || !binding->needsCleanup ||
                                !scopeVarIsOwnedStruct(*binding);
                        }
                        if (borrowedStruct) {
                            returnValue = generateStructDeepCopy(returnValue, returnAst, resultStructType);
                            returnValueCopied = true;
                        }
                    }
                    // If returning an owning variable, skip its local cleanup because
                    // ownership of that binding is transferred to the caller.
                    // Snapshot lives outside the argument guard so the restore can
                    // run after exitToFunctionBaseline() re-created the scope stack.
                    struct SavedFlag { llvm::Value* alloca; bool nc, iw, io; };
                    std::vector<SavedFlag> savedFlags;
                    if (node->argument && !returnValueCopied) {
                        std::set<std::string> transferNames;
                        collectReturnTransferNames(node->argument.get(), transferNames);
                        // Suppression must be scoped to THIS return path. A
                        // `return param` in one branch (e.g. a recursion base case)
                        // disables the parameter's cleanup for the whole function if
                        // the flag mutation persists; sibling returns that do NOT hand
                        // that binding over would then leak its buffer. Snapshot the
                        // pre-suppression flags and restore them after the cleanup for
                        // this path is emitted.
                        for (auto& scopeVars : scopeStack) {
                            for (auto& var : scopeVars) {
                                // A standalone `my<Struct>` binding stores the heap pointer
                                // directly (its LLVM type is a pointer, so the
                                // owned-field scan in scopeVarIsOwnedStruct never
                                // matches it). Returning such a binding hands the
                                // allocated object to the caller, so suppress its
                                // scope-exit reclaim too.
                                bool myStructTransfer = false;
                                if (transferNames.count(var.name) &&
                                    var.ownership == ast::OwnershipKind::MY &&
                                    var.type && var.type->isPointerTy()) {
                                    auto astIt = valueTypeMap.find(var.allocaInst);
                                    if (astIt != valueTypeMap.end() && astIt->second &&
                                        isMyOwnedStructTypeNode(astIt->second.get())) {
                                        myStructTransfer = true;
                                    }
                                }
                                bool transfersOwnership =
                                    transferNames.count(var.name) &&
                                    (var.isVecWithMallocData ||
                                     scopeVarIsOwnedStruct(var) ||
                                     var.ownership == ast::OwnershipKind::OUR ||
                                     var.ownership == ast::OwnershipKind::MILD) ||
                                    myStructTransfer;
                                if (transfersOwnership) {
                                    savedFlags.push_back({var.allocaInst, var.needsCleanup,
                                                          var.isVecWithMallocData, var.isOwnedStruct});
                                    var.needsCleanup = false;
                                    var.isVecWithMallocData = false;
                                    var.isOwnedStruct = false;
                                }
                            }
                        }
                    }
                    exitToFunctionBaseline();
                    for (const auto& sf : savedFlags) {
                        for (auto& scopeVars : scopeStack) {
                            for (auto& var : scopeVars) {
                                if (var.allocaInst == sf.alloca) {
                                    var.needsCleanup = sf.nc;
                                    var.isVecWithMallocData = sf.iw;
                                    var.isOwnedStruct = sf.io;
                                    break;
                                }
                            }
                        }
                    }
                }

                // Phase 6.4: Pop call frame before return
                generatePopFrameCall();

                // Return the value (already wrapped if needed)
                
                
                // If the function is declared void, discard the return value and emit ret void
                if (currentFunction->getReturnType()->isVoidTy()) {
                    builder->CreateRetVoid();
                } else if (returnValue->getType() != currentFunction->getReturnType()) {
                    // Type mismatch: handle gracefully
                    if (currentFunction && currentFunction->getName() == "main") {
                        // For main(), auto-serialize the mismatched return value
                        

                        // Define helpers inline
                        auto getOrDeclFunc = [&](const std::string& name, llvm::FunctionType* ft) -> llvm::Function* {
                            llvm::Function* f = module->getFunction(name);
                            if (!f) f = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, module.get());
                            return f;
                        };
                        auto getConcatFn = [&]() -> llvm::Function* {
                            llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int8PtrType, int8PtrType}, false);
                            return getOrDeclFunc("__vyb_string_concat", ft);
                        };
                        auto serializeOne = [&](llvm::Value* val, llvm::Type* t) -> llvm::Value* {
                            if (!val || !t) return builder->CreateGlobalStringPtr("null");
                            if (t->isIntegerTy(1)) {
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
                                return builder->CreateCall(getOrDeclFunc("__vyb_bool_to_string", ft), {val}, "bool.json");
                            } else if (t->isIntegerTy()) {
                                llvm::Value* v64 = builder->CreateSExtOrTrunc(val, int64Type, "to.i64");
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
                                return builder->CreateCall(getOrDeclFunc("__vyb_int_to_string", ft), {v64}, "int.json");
                            } else if (t->isFloatTy() || t->isDoubleTy()) {
                                llvm::Value* vdbl = t->isFloatTy() ? builder->CreateFPExt(val, doubleType, "to.dbl") : val;
                                llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
                                return builder->CreateCall(getOrDeclFunc("__vyb_float_to_string", ft), {vdbl}, "float.json");
                            }
                            return builder->CreateGlobalStringPtr("null");
                        };

                        llvm::Function* concat = getConcatFn();
                        llvm::Value* jsonStr = nullptr;

                        // Handle array types (including ConstantArray)
                        if (llvm::isa<llvm::ArrayType>(returnValue->getType())) {
                            llvm::ArrayType* arrType = llvm::cast<llvm::ArrayType>(returnValue->getType());
                            unsigned elemCount = arrType->getNumElements();
                            llvm::Type* elemType = arrType->getElementType();
                            jsonStr = builder->CreateGlobalStringPtr("[");
                            for (unsigned i = 0; i < elemCount; i++) {
                                // Get element via GEP from the array value
                                llvm::Value* idx = builder->getInt32(i);
                                llvm::Value* gep = builder->CreateInBoundsGEP(elemType, returnValue, {idx}, "arr.gep");
                                llvm::Value* elem = builder->CreateLoad(elemType, gep, "arr.load");
                                llvm::Value* elemJson = serializeOne(elem, elemType);
                                if (i > 0) {
                                    llvm::Value* sep = builder->CreateGlobalStringPtr(", ");
                                    jsonStr = builder->CreateCall(concat, {jsonStr, sep});
                                }
                                jsonStr = builder->CreateCall(concat, {jsonStr, elemJson});
                            }
                            llvm::Value* close = builder->CreateGlobalStringPtr("]");
                            jsonStr = builder->CreateCall(concat, {jsonStr, close});
                        } else {
                            // Non-array: use serializeOne
                            jsonStr = serializeOne(returnValue, returnValue->getType());
                        }

                        if (jsonStr) builder->CreateCall(getVybPrintlnFunction(), {jsonStr});
                        exitToFunctionBaseline();
                        generatePopFrameCall();
                        builder->CreateRetVoid();
                    } else {
                        // Non-main function: emit a dummy return to avoid crash. A
                        // struct return (e.g. a Future<T>) takes an undef struct;
                        // other types keep the legacy null pointer.
                        llvm::Type* retTy = currentFunction->getReturnType();
                        if (retTy->isStructTy()) {
                            builder->CreateRet(llvm::UndefValue::get(retTy));
                        } else {
                            builder->CreateRet(llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0)));
                        }
                    }
                } else {
                    builder->CreateRet(returnValue);
                }
            }
        } else {
            // Error during argument codegen or argument is null expression (should not happen for valid AST)
            // TODO: Report error (Return argument codegen failed or resulted in null)
            if (currentFunction && currentFunction->getReturnType()->isVoidTy()) {
                // IMPORTANT: Clean up current function scopes before returning
                exitToFunctionBaseline();
                // Phase 6.4: Pop call frame before return
                generatePopFrameCall();
                builder->CreateRetVoid();
            } else if (currentFunction) {
                // Return undef if function expects a non-void type and codegen failed
                // IMPORTANT: Clean up current function scopes before returning
                exitToFunctionBaseline();
                // Phase 6.4: Pop call frame before return
                generatePopFrameCall();
                builder->CreateRet(llvm::UndefValue::get(currentFunction->getReturnType()));
                logError(node->loc, "Return expression codegen failed, returning undef.");
                // A function that returns `undef` is not merely degraded: its callers get
                // whatever the register happens to hold. The module still VERIFIES, so
                // without this the program would be JIT'd and RUN and could fault at
                // runtime -- e.g. `for (x in Vec<mild<A>>)` passed a pointer where an Int
                // was expected and died with exit 139 inside __vyb_int_to_string, after
                // only a type-resolution diagnostic (#427 defect 6). Flag it hard so the
                // pipeline refuses to run the module (the #251 gate); a stray unresolved
                // type elsewhere (a trap/error name, an unused generic) is NOT flagged,
                // because those modules verifiably still run.
                flagHardCodegenError();
            }
        }
    } else {
        // No argument, so it's a void return
        // IMPORTANT: Clean up current function scopes before returning
        exitToFunctionBaseline();
        // Phase 6.4: Pop call frame before return
        generatePopFrameCall();
        if ((currentFunctionAST && nodeNeedsErrorReturn(currentFunctionAST)) || m_currentFunctionFailable) {
            // Failable void functions use a uniform 2-field tuple ABI: {i1 dummy, i8* err}.
            llvm::StructType* returnStructType = llvm::cast<llvm::StructType>(currentFunction->getReturnType());
            llvm::Value* nullErrorPtr = llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0));
            llvm::Value* successStruct = llvm::UndefValue::get(returnStructType);
            successStruct = builder->CreateInsertValue(successStruct, llvm::ConstantInt::getFalse(*context), {0}, "result.void_dummy");
            successStruct = builder->CreateInsertValue(successStruct, nullErrorPtr, {1}, "result.error");
            builder->CreateRet(successStruct);
        } else if (currentAsyncState.isAsync) {
            // Async function with no return value: build an empty Future<T>. A
            // struct-typed Future needs an undef struct (null pointer no longer
            // matches once Future<T> is a real {T*,i32,i64,i8*} struct).
            llvm::Type* retTy = currentFunction->getReturnType();
            if (retTy->isStructTy()) {
                builder->CreateRet(llvm::UndefValue::get(retTy));
            } else {
                builder->CreateRet(llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0)));
            }
        } else {
            builder->CreateRetVoid();
        }
    }
}

void LLVMCodegen::visit(vyb::ast::ExpressionStatement* node) {

    if (node->expression) {
        node->expression->accept(*this);
        // The value of the expression is m_currentLLVMValue, but it's not used by the statement itself.
        //
        // A Vec-typed result thrown away here (`mk("a", "b")` on its own line) has no
        // named owner either, so its element buffer leaks once per evaluation unless
        // it is released now (TODO.md:248: created, consumed and discarded in one
        // statement). Non-last statements only -- the block walker visits a last
        // ExpressionStatement directly to preserve its value for the enclosing
        // binding/return. A named or borrowed source is excluded inside the
        // classifier, and `reclaimVecStorage` never frees a null data pointer.
        llvm::Value* discardedValue = m_currentLLVMValue;
        // VYB_NO_DISCARD_FREE: diagnostics knob. The discarded-temp reclaim is
        // suspected of double-freeing buffers whose "fresh" classification is
        // wrong (the old leaky free masked it; the block pool exposes it).
        static const bool noDiscardFree = getenv("VYB_NO_DISCARD_FREE") != nullptr;
        if (!noDiscardFree && discardedValue && exprProducesFreshVecTemp(node->expression.get())) {
            auto discardedAst = typeOfNode(node->expression);
            if (discardedAst) {
                llvm::Type* discardedTy = discardedValue->getType()->isStructTy()
                    ? discardedValue->getType()
                    : codegenType(const_cast<vyb::ast::TypeNode*>(discardedAst.get()));
                reclaimVecStorage(discardedValue, discardedTy, discardedAst.get(), "vecstmt.tmp");
            }
        }
        // Same leak for a discarded `Vec<scalar>?` (`socket_recv_bytes_exact(fd, 8)`
        // to drain a frame, `read_bytes(f)` for its side effect): the optional's
        // present payload owns a malloc'd buffer that a binding would free on scope
        // exit and a `match` frees through its scrutinee temp, but a bare statement
        // dropped it. The same fresh-call classifier applies (accessors that alias
        // the receiver and named/field reads are excluded).
        else if (!noDiscardFree && discardedValue && discardedValue->getType()->isStructTy() &&
                 exprProducesFreshOptionalVecTemp(node->expression.get())) {
            reclaimOptionalScalarVecPayload(discardedValue, "optvecstmt.tmp");
        }
    }
    if (!inTrapHandler) {
        m_currentLLVMValue = nullptr; // Expression statement doesn't produce a value for further expressions
    }
}

void LLVMCodegen::visit(vyb::ast::IfStatement* node) {
    node->test->accept(*this);
    llvm::Value* conditionValue = m_currentLLVMValue;
    if (!conditionValue) {
        logError(node->loc, "Condition of if statement is null.");
        return;
    }

    // Convert condition to i1 if necessary
    if (conditionValue->getType()->isPointerTy()) {
        // Treat pointer as true if not null, false if null
        conditionValue = builder->CreateIsNotNull(conditionValue, "ptrcond");
    } else if (conditionValue->getType()->isIntegerTy() && conditionValue->getType() != int1Type) {
        // Treat non-zero integer as true, zero as false
        conditionValue = builder->CreateICmpNE(
            conditionValue,
            llvm::ConstantInt::get(conditionValue->getType(), 0),
            "intcond_tobool"
        );
    } else if (conditionValue->getType() != int1Type) {
         // If not boolean, pointer, or integer, it's an error.
         logError(node->test->loc, "If condition is not boolean or convertible to boolean (type: " + getTypeName(conditionValue->getType()) + "). Treating as false.");
         conditionValue = llvm::ConstantInt::get(int1Type, 0); // Treat as false to prevent IR errors
    }


    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    if (!parentFunction) { // Should not happen if we are generating code inside a function
        logError(node->loc, "Cannot create blocks for if statement: not in a function.");
        return;
    }

    llvm::BasicBlock* thenBB = llvm::BasicBlock::Create(*context, "then", parentFunction);
    llvm::BasicBlock* elseBB = nullptr;
    // Create mergeBB detached and insert it at the end only if it's used. The
    // function epilogue only terminates the function's back() block, so mergeBB
    // must be appended last when live. When all paths return it is unused; we
    // reclaim it below via deleteValue() (it previously leaked).
    llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(*context, "ifcont");

    if (node->alternate) {
        elseBB = llvm::BasicBlock::Create(*context, "else", parentFunction);
        builder->CreateCondBr(conditionValue, thenBB, elseBB);
    } else {
        builder->CreateCondBr(conditionValue, thenBB, mergeBB);
    }

    // Emit then block
    builder->SetInsertPoint(thenBB);
    node->consequent->accept(*this);
    if (!builder->GetInsertBlock()->getTerminator()) { // If 'then' doesn't end with a return/break
        builder->CreateBr(mergeBB);
    }
    // thenBB = builder->GetInsertBlock(); // Update thenBB to the actual end block of the 'then' part

    // Emit else block
    if (node->alternate) {
        // parentFunction->getBasicBlockList().push_back(elseBB); // Create already adds it
        builder->SetInsertPoint(elseBB);
        node->alternate->accept(*this);
        if (!builder->GetInsertBlock()->getTerminator()) { // If 'else' doesn't end with a return/break
            builder->CreateBr(mergeBB);
        }
        // elseBB = builder->GetInsertBlock(); // Update elseBB
    }

    // If mergeBB is not used by any predecessors (e.g. both then and else return), it can be removed.
    // However, LLVM's dead code elimination should handle this.
    // We must add mergeBB to the function if it has predecessors.
    if (!mergeBB->use_empty() || (!node->alternate && thenBB->getTerminator() && !llvm::isa<llvm::ReturnInst>(thenBB->getTerminator()))) { // if no alternate, and thenBB doesn't return, it must branch to mergeBB
        // parentFunction->getBasicBlockList().push_back(mergeBB); // OLD - private member
        if (!mergeBB->getParent()) { // Only insert if not already part of a function
             mergeBB->insertInto(parentFunction);
        }
        builder->SetInsertPoint(mergeBB);
    } else {
        // mergeBB was never added to the function, so we can't call eraseFromParent()
        if (mergeBB->getParent()) {
            mergeBB->eraseFromParent();
        } else {
            // Detached and unused: reclaim the block to avoid leaking it.
            mergeBB->deleteValue();
        }
    }

    // If IfStatement were an expression, a PHI node would be needed here.
    // For now, IfStatement does not produce a value.
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::WhileStatement* node) {
    llvm::Function* parentFunc = builder->GetInsertBlock()->getParent();
    if (!parentFunc) {
        logError(node->loc, "Cannot create while loop: not in a function.");
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::BasicBlock* loopHeaderBB = llvm::BasicBlock::Create(*context, "loop.header", parentFunc);
    llvm::BasicBlock* loopBodyBB = llvm::BasicBlock::Create(*context, "loop.body", parentFunc);
    llvm::BasicBlock* loopExitBB = llvm::BasicBlock::Create(*context, "loop.exit", parentFunc);

    // Jump to header
    builder->CreateBr(loopHeaderBB);

    // Populate header: condition check
    builder->SetInsertPoint(loopHeaderBB);
    node->test->accept(*this); // Evaluate condition
    llvm::Value* condVal = m_currentLLVMValue;
    if (!condVal) {
        logError(node->test->loc, "While loop condition is null.");
        // Treat as false and branch to exit to avoid crashing
        builder->CreateBr(loopExitBB);
    } else {
        if (condVal->getType() != int1Type) { // Ensure condition is i1
            // Convert to boolean if necessary (e.g., integer to bool: 0 is false, non-0 is true)
            if (condVal->getType()->isPointerTy()) {
                condVal = builder->CreateIsNotNull(condVal, "ptrcond_while");
            } else if (condVal->getType()->isIntegerTy()) {
                condVal = builder->CreateICmpNE(condVal, llvm::Constant::getNullValue(condVal->getType()), "whilecond_tobool");
            } else {
                logError(node->test->loc, "While loop condition is not boolean or convertible to boolean. Treating as false.");
                condVal = llvm::ConstantInt::get(int1Type, 0);
            }
        }
        builder->CreateCondBr(condVal, loopBodyBB, loopExitBB);
    }

    // Populate body
    builder->SetInsertPoint(loopBodyBB);
    // The LoopContext struct in codegen.hpp is {llvm::BasicBlock *loopHeader, *loopBody, *loopUpdate, *loopExit;}
    // For a 'while' loop, the 'update' block is effectively the header where the condition is re-evaluated.
    pushLoop(loopHeaderBB, loopBodyBB, loopHeaderBB /*update is header for while*/, loopExitBB, node->label);
    node->body->accept(*this); // Generate loop body
    popLoop(); // Pop loop context

    if (!builder->GetInsertBlock()->getTerminator()) { // If body doesn't end with break/return
        builder->CreateBr(loopHeaderBB); // Jump back to header
    }

    // Continue codegen in the exit block. If the loop body contains an `if`,
    // that if's merge block will have been appended *after* loop.exit, leaving
    // loop.exit out of the back() slot so the implicit-return epilogue would
    // miss (or mis-terminate) it and fail IR verification. Move loop.exit to
    // the very end of the block list now that the body is complete.
    if (parentFunc->size() > 1) {
        loopExitBB->moveAfter(&parentFunc->back());
    }

    // Continue codegen in the exit block
    builder->SetInsertPoint(loopExitBB);
    m_currentLLVMValue = nullptr; // While statement itself doesn't produce a value
}

void LLVMCodegen::visit(vyb::ast::PassStatement* node) {
    // Pass statement is used inside select expression or match block arms to
    // yield a value. It stores into the enclosing expression's result slot and
    // branches to its end block.
    if (yieldContextStack_.empty()) {
        logError(node->loc, "Pass statement can only be used inside select/match expression blocks.");
        m_currentLLVMValue = nullptr;
        return;
    }

    YieldContext& currentYield = yieldContextStack_.back();

    // Codegen the pass value
    if (node->argument) {
        node->argument->accept(*this);
        llvm::Value* passValue = m_currentLLVMValue;

        // During type inference, just keep the value and return
        if (infer_types_only) {
            m_currentLLVMValue = passValue;
            return;
        }

        if (passValue && currentYield.resultAlloca) {
            // Store the value in the result alloca (wrapping char* -> String if needed)
            storeIntoResultSlot(passValue, currentYield.resultAlloca, node->loc);

            // Branch to the end block
            builder->CreateBr(currentYield.endBlock);
        } else {
            logError(node->loc, "Failed to generate code for pass value.");
        }
    } else {
        logError(node->loc, "Pass statement requires an expression.");
    }

    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::BreakStatement* node) {
    if (loopStack.empty()) {
        logError(node->loc, "Break statement outside of a loop.");
        m_currentLLVMValue = nullptr;
        return;
    }
    // With a label, break the matching enclosing loop; otherwise the innermost.
    LoopContext* target = &loopStack.back();
    if (!node->label.empty()) {
        target = nullptr;
        for (auto it = loopStack.rbegin(); it != loopStack.rend(); ++it) {
            if (it->label == node->label) { target = &(*it); break; }
        }
        if (!target) {
            logError(node->loc, "Unknown loop label '" + node->label + "' for break.");
            m_currentLLVMValue = nullptr;
            return;
        }
    }
    LoopContext& currentLoop = *target;
    // Member name is loopExit based on struct LoopContext definition in codegen.hpp
    if (!currentLoop.loopExit) {
         logError(node->loc, "Invalid loop context: exit block is null for break.");
         m_currentLLVMValue = nullptr;
         return;
    }
    // Release owned resources declared in scopes the loop opened before leaving
    // it; without this, a break skips the loop body's end-of-scope cleanup.
    cleanupScopesToBaseline(currentLoop.scopeBaseline);
    builder->CreateBr(currentLoop.loopExit);
    m_currentLLVMValue = nullptr;
    // Note: After a break, the current block is terminated.
    // We might need to create a new block if code generation is supposed to continue after the break
    // in the same scope, but typically break is the last thing in its path.
    // For simplicity, we assume subsequent code is unreachable or handled by block structure.
}

void LLVMCodegen::visit(vyb::ast::ContinueStatement* node) {
    if (loopStack.empty()) {
        logError(node->loc, "Continue statement outside of a loop.");
        m_currentLLVMValue = nullptr;
        return;
    }
    // With a label, continue the matching enclosing loop; otherwise the innermost.
    LoopContext* target = &loopStack.back();
    if (!node->label.empty()) {
        target = nullptr;
        for (auto it = loopStack.rbegin(); it != loopStack.rend(); ++it) {
            if (it->label == node->label) { target = &(*it); break; }
        }
        if (!target) {
            logError(node->loc, "Unknown loop label '" + node->label + "' for continue.");
            m_currentLLVMValue = nullptr;
            return;
        }
    }
    LoopContext& currentLoop = *target;
    // Member name is loopUpdate based on struct LoopContext definition in codegen.hpp
     if (!currentLoop.loopUpdate) {
         logError(node->loc, "Invalid loop context: update/header block is null for continue.");
         m_currentLLVMValue = nullptr;
         return;
    }
    // The current iteration's loop-body scopes are being left; release anything
    // they own before jumping back to the header so it isn't leaked.
    cleanupScopesToBaseline(currentLoop.scopeBaseline);
    builder->CreateBr(currentLoop.loopUpdate);
    m_currentLLVMValue = nullptr;
    // Similar to break, continue terminates the current path in the block.
}

void LLVMCodegen::visit(vyb::ast::ForStatement* node) {
    llvm::Function* parentFunc = builder->GetInsertBlock()->getParent();
    if (!parentFunc) {
        logError(node->loc, "Cannot create for loop: not in a function.");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Create blocks for the loop parts
    llvm::BasicBlock* initBB = llvm::BasicBlock::Create(*context, "for.init", parentFunc);
    llvm::BasicBlock* condBB = llvm::BasicBlock::Create(*context, "for.cond", parentFunc);
    llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(*context, "for.body", parentFunc);
    llvm::BasicBlock* updateBB = llvm::BasicBlock::Create(*context, "for.update", parentFunc);
    llvm::BasicBlock* exitBB = llvm::BasicBlock::Create(*context, "for.exit", parentFunc);

    // Initializer block
    builder->CreateBr(initBB);
    builder->SetInsertPoint(initBB);
    if (node->init) {
        node->init->accept(*this); // Generate initializer code
    }
    builder->CreateBr(condBB); // Fall through to condition check

    // Condition block
    builder->SetInsertPoint(condBB);
    if (node->test) {
        node->test->accept(*this); // Evaluate condition
        llvm::Value* condVal = m_currentLLVMValue;
        if (!condVal) {
            logError(node->test->loc, "For loop condition is null. Treating as false.");
            condVal = llvm::ConstantInt::get(int1Type, 0);
        }
        if (condVal->getType() != int1Type) { // Ensure condition is i1
             if (condVal->getType()->isPointerTy()) {
                condVal = builder->CreateIsNotNull(condVal, "ptrcond_for");
            } else if (condVal->getType()->isIntegerTy()) {
                condVal = builder->CreateICmpNE(condVal, llvm::Constant::getNullValue(condVal->getType()), "forcond_tobool");
            } else {
                logError(node->test->loc, "For loop condition is not boolean or convertible. Treating as false.");
                condVal = llvm::ConstantInt::get(int1Type, 0);
            }
        }
        builder->CreateCondBr(condVal, bodyBB, exitBB);
    } else {
        // No condition means infinite loop (or until break)
        builder->CreateBr(bodyBB);
    }

    // Body block
    builder->SetInsertPoint(bodyBB);
    pushLoop(condBB, bodyBB, updateBB, exitBB, node->label);
    node->body->accept(*this); // Generate loop body
    popLoop();
    if (!builder->GetInsertBlock()->getTerminator()) { // If body doesn't end with break/return
        builder->CreateBr(updateBB); // Jump to update block
    }

    // Update block
    builder->SetInsertPoint(updateBB);
    if (node->update) {
        node->update->accept(*this); // Generate update code
    }
    builder->CreateBr(condBB); // Jump back to condition check

    // Exit block
    builder->SetInsertPoint(exitBB);
    m_currentLLVMValue = nullptr; // For statement itself doesn't produce a value
}

void LLVMCodegen::visit(vyb::ast::TryStatement* node) {
    // NOTE: This is a simplified implementation without actual exception handling (e.g., landing pads).
    // It will execute the try block, and if a finally block exists, it will execute it.
    // Catch block is ignored for now as proper C++ style exception handling is complex in LLVM IR
    // without specific runtime support or a personality function.

    logError(node->loc, "TryStatement codegen is currently a stub and does not handle exceptions.");

    llvm::Function* parentFunc = builder->GetInsertBlock()->getParent();
    if (!parentFunc) {
        logError(node->loc, "Cannot create try-finally: not in a function.");
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::BasicBlock* tryBB = llvm::BasicBlock::Create(*context, "try.block", parentFunc);
    llvm::BasicBlock* finallyBB = nullptr;
    llvm::BasicBlock* contBB = llvm::BasicBlock::Create(*context, "try.cont", parentFunc);

    builder->CreateBr(tryBB);
    builder->SetInsertPoint(tryBB);
    if (node->tryBlock) {
        node->tryBlock->accept(*this);
    }
    // If try block did not terminate, branch to finally or continue
    if (!builder->GetInsertBlock()->getTerminator()) {
        if (node->finallyBlock) {
            finallyBB = llvm::BasicBlock::Create(*context, "finally.block", parentFunc);
            builder->CreateBr(finallyBB);
        } else {
            builder->CreateBr(contBB);
        }
    }

    if (node->catchBlock) {
        logError(node->loc, "Catch blocks in TryStatement are not yet supported in codegen.");
        // To make it somewhat valid, if there was a catch block, we might need another path.
        // For now, it's ignored.
    }

    if (node->finallyBlock) {
        if (!finallyBB) { // Should have been created if node->finallyBlock exists
             finallyBB = llvm::BasicBlock::Create(*context, "finally.block", parentFunc);
        }
        builder->SetInsertPoint(finallyBB);
        node->finallyBlock->accept(*this);
        // If finally block did not terminate, branch to continue block
        if (!builder->GetInsertBlock()->getTerminator()) {
            builder->CreateBr(contBB);
        }
    }

    builder->SetInsertPoint(contBB);
    m_currentLLVMValue = nullptr; // Try statement itself doesn't produce a value
}

void LLVMCodegen::visit(vyb::ast::FreedomStatement* node) {
    // For LLVM codegen, an freedom block doesn't typically translate to specific LLVM instructions.
    // Its purpose is to bypass semantic checks in the Vyb language itself.
    // So, we just visit the inner block.
    if (node->block) {
        node->block->accept(*this);
    }
    // An freedom statement, like a regular block, doesn't produce a value for further expressions.
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::EmptyStatement* node) {
    // EmptyStatement doesn't produce any code or value
    // It's essentially a no-op in the LLVM IR
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::ThrowStatement* node) {
    // TODO: Old throw statement - consider deprecating in favor of fail
    // Get the current function
    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Throw statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the expression to throw
    if (!node->expr) {
        logError(node->loc, "Throw statement missing expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    node->expr->accept(*this);
    llvm::Value* exceptionValue = m_currentLLVMValue;
    if (!exceptionValue) {
        logError(node->expr->loc, "Failed to evaluate throw expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get exception object type info if available
    // For now, we'll assume all exceptions are compatible with a common exception interface

    // For basic implementation, we'll call a runtime function to handle the exception
    std::vector<llvm::Type*> throwFuncParamTypes = {
        llvm::PointerType::get(*context, 0) // Generic pointer to exception object
    };

    llvm::FunctionType* throwFuncType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(*context),
        throwFuncParamTypes,
        false
    );

    // Get or create the throw function
    llvm::Function* throwFunc = module->getFunction("__vyb_throw_exception");
    if (!throwFunc) {
        throwFunc = llvm::Function::Create(
            throwFuncType,
            llvm::Function::ExternalLinkage,
            "__vyb_throw_exception",
            module.get()
        );
    }

    // Cast exception value to void* if necessary
    llvm::Value* exceptionPtr = exceptionValue;
    if (!exceptionPtr->getType()->isPointerTy()) {
        // If the exception isn't already a pointer, store it in memory
        llvm::AllocaInst* temp = builder->CreateAlloca(
            exceptionValue->getType(),
            nullptr,
            "exception.tmp"
        );
        builder->CreateStore(exceptionValue, temp);
        exceptionPtr = temp;
    }

    // Cast to i8* (void*)
    exceptionPtr = builder->CreateBitCast(
        exceptionPtr,
        llvm::PointerType::get(*context, 0),
        "exception.i8ptr"
    );

    // Call the throw function
    builder->CreateCall(throwFunc, { exceptionPtr });

    // After throwing, execution doesn't continue
    builder->CreateUnreachable();

    // Create a new block for any following code (though it will be unreachable)
    llvm::BasicBlock* unreachableBB = llvm::BasicBlock::Create(*context, "after.throw", function);
    builder->SetInsertPoint(unreachableBB);

    // Throw doesn't produce a value
    m_currentLLVMValue = nullptr;

    logWarning(node->loc, "ThrowStatement implemented with basic functionality. Full exception handling support requires additional runtime support.");
}

void LLVMCodegen::codegenMatch(vyb::ast::MatchStatement* node, llvm::AllocaInst* resultAlloca) {
    // True when the scrutinee is a vyb_io_* intrinsic call: those temps are born
    // without a needsCleanup registration, so the match's own temp cleanup never
    // releases their inner String buffers (the read_at registry leak).
    bool scrutineeIsIoIntrinsic = false;
    // Get the current function
    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Match statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the expression to match
    if (!node->expr) {
        logError(node->loc, "Match statement missing expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    node->expr->accept(*this);
    llvm::Value* matchValue = m_currentLLVMValue;
    if (node->expr) {
        if (auto* sc = dynamic_cast<vyb::ast::CallExpression*>(node->expr.get())) {
            if (auto* cid = dynamic_cast<vyb::ast::Identifier*>(sc->callee.get())) {
                // The imported io names are read_at/read_all/etc (the vyb_io_ prefix
            // is only the runtime symbol name): the check must match the SOURCE
            // names or the transfer never fires in callees (probe7's double
            // retain: the callee's s = t kept both the stringOverwrite retain
            // and the payload-bind retain).
            if (cid->name.rfind("vyb_io_", 0) == 0 ||
                cid->name == "read_at" || cid->name == "read_all" ||
                cid->name == "read_bytes" || cid->name == "read_bytes_at")
                scrutineeIsIoIntrinsic = true;
            }
        }
    }
    if (!matchValue) {
        logError(node->expr->loc, "Failed to evaluate match expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Store match value in a temporary variable if not already a simple value
    // This prevents re-evaluation if the expression has side effects
    llvm::AllocaInst* matchTemp = nullptr;
    // STEP 128: did the #227 path register the scrutinee temp for scope-exit cleanup? If the scrutinee is one of the
    // io byte-read intrinsics and typeOfNode() could not name its `Vec<UInt8>?` type, nothing is registered and the
    // owned payload is never freed -- measured: 300 x 12.6 MB reads grew RSS by a whole buffer per call (and a
    // second buffer per copy out of the arm). The reclaim below closes that hole for the intrinsic scrutinee only,
    // which is the one case where the match temp is the sole owner.
    bool matchTmpRegistered = false;
    if (!matchValue->getType()->isIntegerTy() &&
        !matchValue->getType()->isFloatingPointTy() &&
        !matchValue->getType()->isPointerTy()) {
        matchTemp = builder->CreateAlloca(
            matchValue->getType(),
            nullptr,
            "match.value"
        );
        builder->CreateStore(matchValue, matchTemp);
        matchValue = builder->CreateLoad(matchTemp->getAllocatedType(), matchTemp, "match.value.load");

        // #227: when the scrutinee is a fresh call result (an owned temporary by
        // value — e.g. `io::read_bytes(f)` -> `Vec<UInt8>?`), matchTemp is its
        // only owner, so register it for cleanup and the owned payload (its
        // malloc'd buffer) is freed on scope exit. A named-variable, member, or
        // index scrutinee is an lvalue/borrow whose real owner frees it; matchTemp
        // then only aliases it and MUST NOT be registered (double-free).
        if (dynamic_cast<ast::CallExpression*>(node->expr.get()) && typeOfNode(node->expr)) {
            valueTypeMap[matchTemp] = typeOfNode(node->expr);
            registerVariable("__match_tmp", matchTemp, matchValue,
                             ast::OwnershipKind::MY, matchTemp->getAllocatedType(), true);
            matchTmpRegistered = true;
        }
    }

    // Create basic blocks for each case and the end of match
    llvm::BasicBlock* defaultBB = nullptr;
    llvm::BasicBlock* endMatchBB = llvm::BasicBlock::Create(*context, "match.end"); // Don't add to function yet

    // For a value-returning match expression, expose a yield context so that
    // `pass` inside a block arm stores into the shared result slot and branches
    // to the end block.
    if (resultAlloca) {
        yieldContextStack_.push_back(YieldContext{endMatchBB, resultAlloca});
    }

    std::vector<llvm::BasicBlock*> caseBBs;
    std::vector<llvm::BasicBlock*> caseBodyBBs;

    // Create basic blocks for all cases
    for (size_t i = 0; i < node->cases.size(); i++) {
        llvm::BasicBlock* caseBB = llvm::BasicBlock::Create(
            *context,
            "match.case." + std::to_string(i),
            function
        );
        caseBBs.push_back(caseBB);

        llvm::BasicBlock* caseBodyBB = llvm::BasicBlock::Create(
            *context,
            "match.case.body." + std::to_string(i),
            function
        );
        caseBodyBBs.push_back(caseBodyBB);
    }

    // Create default case if needed
    defaultBB = llvm::BasicBlock::Create(*context, "match.default", function);

    // Build the initial branches for pattern matching
    llvm::BasicBlock* nextCaseBB = caseBBs[0];
    builder->CreateBr(nextCaseBB);

    // Check if there's a wildcard pattern (nullptr) in the cases
    bool hasWildcard = false;
    for (size_t ci = 0; ci < node->cases.size(); ++ci) {
        // A guarded wildcard is not exhaustive, so it does not count as an
        // unconditional catch-all for the default block.
        if (!node->cases[ci].first && !(ci < node->guards.size() && node->guards[ci])) {
            hasWildcard = true;
            break;
        }
    }

    // If the matched value is an enum, variant patterns such as `Circle(r)` or
    // `Unit` dispatch on the runtime tag. C-like enums are a scalar i64 tag, so
    // resolve by the AST type name (which is unambiguous) rather than requiring a
    // struct type; fall back to a structural lookup for data-carrying enums.
    const TaggedEnumInfo* matchedEnum =
        (node->expr && typeOfNode(node->expr)) ? findTaggedEnum(typeOfNode(node->expr).get()) : nullptr;
    if (!matchedEnum && matchValue && matchValue->getType()->isStructTy()) {
        matchedEnum = findTaggedEnum(matchValue->getType());
    }

    // A match over a native optional `T?` (a `{ value, hasValue }` struct): the
    // present arm is a bare binding pattern and the `?` wildcard is the absent
    // arm. Detect it from the scrutinee's AST type, or structurally from the
    // two-field struct whose second element is an i1 flag.
    bool matchedOptional =
        (node->expr && typeOfNode(node->expr)) &&
        dynamic_cast<ast::OptionalType*>(typeOfNode(node->expr).get()) != nullptr;
    if (!matchedOptional && matchValue && matchValue->getType()->isStructTy()) {
        auto* st = llvm::dyn_cast<llvm::StructType>(matchValue->getType());
        if (st && st->getNumElements() == 2 && st->getElementType(1)->isIntegerTy(1)) {
            matchedOptional = true;
        }
    }

    // #292: the same holds for a native optional whose unguarded arms cover both
    // states, so its no-match default is likewise unreachable.
    if (matchedOptional && !hasWildcard) {
        bool absentCovered = false, presentCovered = false;
        for (size_t i = 0; i < node->cases.size(); ++i) {
            if (i < node->guards.size() && node->guards[i]) continue; // guarded: partial
            auto& pat = node->cases[i].first;
            if (!pat) absentCovered = true;                  // `?` wildcard = absent arm
            else if (dynamic_cast<ast::NilLiteral*>(pat.get())) absentCovered = true;
            else if (dynamic_cast<ast::Identifier*>(pat.get())) presentCovered = true;
        }
        if (absentCovered && presentCovered) {
            hasWildcard = true; // exhaustive: the no-match default is unreachable
        }
    }

    // Exhaustiveness: a match is exhaustive when it has an unguarded wildcard or,
    // for a tagged-union enum, arms that cover every variant. An exhaustive match
    // has an impossible default (no-match) path, so its default block is marked
    // `unreachable`; this lets a function whose arms all `return` compile cleanly
    // without a spurious "may not return on all paths" diagnostic.
    if (matchedEnum && !hasWildcard) {
        std::set<std::string> covered;
        for (size_t i = 0; i < node->cases.size(); ++i) {
            auto& pat = node->cases[i].first;
            if (!pat) { hasWildcard = true; break; }
            // A guarded arm covers only the subset where its guard is true, so
            // it does not establish unconditional coverage of its variant.
            bool guarded = (i < node->guards.size() && node->guards[i]);
            if (guarded) continue;
            std::string vname;
            if (auto* ctor = dynamic_cast<ast::ConstructionExpression*>(pat.get())) {
                auto* tv = ctor->constructedType
                    ? dynamic_cast<ast::TypeName*>(ctor->constructedType.get()) : nullptr;
                if (tv && tv->identifier) vname = tv->identifier->name;
            } else if (auto* idp = dynamic_cast<ast::Identifier*>(pat.get())) {
                vname = idp->name;
            }
            if (!vname.empty()) covered.insert(vname);
        }
        if (covered.size() == matchedEnum->variantTags.size()) {
            hasWildcard = true; // exhaustive: the no-match default is unreachable
        }
    }

    // Generate code for each case
    for (size_t i = 0; i < node->cases.size(); i++) {
        // Set insertion point to this case's pattern matching block
        builder->SetInsertPoint(caseBBs[i]);

        // Get the case pattern and body
        auto& casePattern = node->cases[i].first;
        auto& caseBody = node->cases[i].second;

        // Default pattern (underscore/wildcard) just branches to the body
        const ast::StructPattern* pendingStructPattern = nullptr;
        // Variant pattern holder: when a case matches a data-carrying enum
        // variant, extract its payload fields into these named bindings.
        llvm::StructType* pendingVariantPayloadTy = nullptr;
        std::vector<std::string> pendingVariantBindings;
        std::vector<std::shared_ptr<vyb::ast::TypeNode>> pendingVariantBindTypes;
        std::string pendingOptionalPayload;
        std::shared_ptr<vyb::ast::TypeNode> pendingOptionalPayloadType;
        std::vector<llvm::AllocaInst*> armRetainedStringBindings;
        // STEP 129: arm-scoped bindings whose payload is a Vec of primitive scalars. Binding the payload out of the
        // optional COPIES it (copyOwnedValueForBinding), and the arm-scoped binding is dropped without running the
        // scope cleanup -- so that copy leaked one whole buffer per arm entry (VybForge: ~17 MB per 12.6 MB read,
        // probe_u8_shapes.vyb shape A). These are reclaimed when the arm falls through, exactly like the retained
        // String bindings above.
        std::vector<llvm::AllocaInst*> armOwnedVecBindings;
        llvm::Value* isMatch = nullptr;
        if (matchedOptional) {
            // Native `T?`: branch on the present flag (field 1). `nil` is the
            // absent arm, a bare binding pattern is the present arm (and binds
            // payload field 0), and the `?` wildcard keeps its existing meaning
            // here: the absent arm, unbound (#292).
            llvm::Value* hasVal = builder->CreateExtractValue(matchValue, 1, "opt.present");
            auto* nilPat = casePattern ? dynamic_cast<ast::NilLiteral*>(casePattern.get()) : nullptr;
            if (!casePattern || nilPat) {
                isMatch = builder->CreateNot(hasVal, "opt.absent");
            } else {
                isMatch = hasVal;
                auto* pid = dynamic_cast<ast::Identifier*>(casePattern.get());
                if (!pid) {
                    logError(casePattern->loc, "An optional match present arm must bind a bare value.");
                    isMatch = llvm::ConstantInt::getFalse(*context);
                } else {
                    pendingOptionalPayload = pid->name;
                    if (node->expr && typeOfNode(node->expr)) {
                        if (auto* ot = dynamic_cast<ast::OptionalType*>(typeOfNode(node->expr).get())) {
                            if (ot->containedType) {
                                pendingOptionalPayloadType =
                                    std::shared_ptr<vyb::ast::TypeNode>(ot->containedType->clone());
                            }
                        }
                    }
                }
            }
            llvm::BasicBlock* nextBlock = (i < node->cases.size() - 1) ? caseBBs[i+1] : defaultBB;
            builder->CreateCondBr(isMatch, caseBodyBBs[i], nextBlock);
        } else if (!casePattern) {
            builder->CreateBr(caseBodyBBs[i]);
        } else {
            // Check if this is a comparison pattern (e.g., >= 18, < 0)
            bool isComparisonPattern = (casePattern->getType() == vyb::ast::NodeType::COMPARISON_PATTERN);

            llvm::Value* isMatch = nullptr;

            if (auto* sp = dynamic_cast<ast::StructPattern*>(casePattern.get())) {
                // Struct destructuring: the matched value must be a struct. Vyb
                // statically types structs (no runtime type tags), so a struct
                // pattern always matches; its fields are bound in the case body.
                if (!matchValue->getType()->isStructTy()) {
                    logError(sp->loc, "Struct destructuring pattern requires a struct match value");
                    isMatch = llvm::ConstantInt::getFalse(*context);
                } else {
                    isMatch = llvm::ConstantInt::getTrue(*context);
                    pendingStructPattern = sp;
                }
            } else if (auto* range = dynamic_cast<ast::RangeExpression*>(casePattern.get())) {
                // Range pattern `start..end` (inclusive): matchValue in [start, end].
                if (!matchValue->getType()->isIntegerTy() &&
                    !matchValue->getType()->isFloatingPointTy()) {
                    logError(range->loc, "Range pattern requires integer or float values");
                    isMatch = llvm::ConstantInt::getFalse(*context);
                } else {
                    bool isInt = matchValue->getType()->isIntegerTy();
                    range->start->accept(*this);
                    llvm::Value* startValue = m_currentLLVMValue;
                    range->end->accept(*this);
                    llvm::Value* endValue = m_currentLLVMValue;
                    if (!startValue || !endValue) {
                        logError(range->loc, "Failed to evaluate range pattern bounds");
                        isMatch = llvm::ConstantInt::getFalse(*context);
                    } else {
                        llvm::Value* ge = isInt
                            ? builder->CreateICmpSGE(matchValue, startValue, "match.range.ge")
                            : builder->CreateFCmpOGE(matchValue, startValue, "match.range.fge");
                        llvm::Value* le = isInt
                            ? builder->CreateICmpSLE(matchValue, endValue, "match.range.le")
                            : builder->CreateFCmpOLE(matchValue, endValue, "match.range.fle");
                        isMatch = builder->CreateAnd(ge, le, "match.range.and");
                    }
                }
            } else if (isComparisonPattern) {
                // Handle comparison pattern
                auto* compPattern = static_cast<vyb::ast::ComparisonPattern*>(casePattern.get());

                // Evaluate the comparison value
                compPattern->value->accept(*this);
                llvm::Value* patternValue = m_currentLLVMValue;
                if (!patternValue) {
                    logError(compPattern->value->loc, "Failed to evaluate comparison pattern value");
                    m_currentLLVMValue = nullptr;
                    return;
                }

                // Perform the comparison based on the operator
                if (matchValue->getType()->isIntegerTy() && patternValue->getType()->isIntegerTy()) {
                    // Integer comparison
                    switch (compPattern->op.type) {
                        case vyb::TokenType::LT:
                            isMatch = builder->CreateICmpSLT(matchValue, patternValue, "match.cmp.lt");
                            break;
                        case vyb::TokenType::LTEQ:
                            isMatch = builder->CreateICmpSLE(matchValue, patternValue, "match.cmp.le");
                            break;
                        case vyb::TokenType::GT:
                            isMatch = builder->CreateICmpSGT(matchValue, patternValue, "match.cmp.gt");
                            break;
                        case vyb::TokenType::GTEQ:
                            isMatch = builder->CreateICmpSGE(matchValue, patternValue, "match.cmp.ge");
                            break;
                        case vyb::TokenType::EQEQ:
                            isMatch = builder->CreateICmpEQ(matchValue, patternValue, "match.cmp.eq");
                            break;
                        case vyb::TokenType::NOTEQ:
                            isMatch = builder->CreateICmpNE(matchValue, patternValue, "match.cmp.ne");
                            break;
                        default:
                            logError(compPattern->loc, "Unknown comparison operator in pattern");
                            isMatch = llvm::ConstantInt::getFalse(*context);
                            break;
                    }
                } else if (matchValue->getType()->isFloatingPointTy() && patternValue->getType()->isFloatingPointTy()) {
                    // Float comparison
                    switch (compPattern->op.type) {
                        case vyb::TokenType::LT:
                            isMatch = builder->CreateFCmpOLT(matchValue, patternValue, "match.cmp.flt");
                            break;
                        case vyb::TokenType::LTEQ:
                            isMatch = builder->CreateFCmpOLE(matchValue, patternValue, "match.cmp.fle");
                            break;
                        case vyb::TokenType::GT:
                            isMatch = builder->CreateFCmpOGT(matchValue, patternValue, "match.cmp.fgt");
                            break;
                        case vyb::TokenType::GTEQ:
                            isMatch = builder->CreateFCmpOGE(matchValue, patternValue, "match.cmp.fge");
                            break;
                        case vyb::TokenType::EQEQ:
                            isMatch = builder->CreateFCmpOEQ(matchValue, patternValue, "match.cmp.feq");
                            break;
                        case vyb::TokenType::NOTEQ:
                            isMatch = builder->CreateFCmpONE(matchValue, patternValue, "match.cmp.fne");
                            break;
                        default:
                            logError(compPattern->loc, "Unknown comparison operator in pattern");
                            isMatch = llvm::ConstantInt::getFalse(*context);
                            break;
                    }
                } else {
                    logError(compPattern->loc, "Comparison pattern requires integer or float types");
                    isMatch = llvm::ConstantInt::getFalse(*context);
                }
            } else if (matchedEnum && dynamic_cast<ast::ConstructionExpression*>(casePattern.get())) {
                // Enum variant pattern with payload: `Circle(r)`, `Rect(a, b)`.
                auto* ctor = static_cast<ast::ConstructionExpression*>(casePattern.get());
                auto* tv = ctor->constructedType ? dynamic_cast<ast::TypeName*>(ctor->constructedType.get()) : nullptr;
                if (tv && tv->identifier) {
                    auto tagIt = matchedEnum->variantTags.find(tv->identifier->name);
                    if (tagIt != matchedEnum->variantTags.end()) {
                        llvm::Value* tagVal = builder->CreateExtractValue(matchValue, 0, "enum.tag");
                        isMatch = builder->CreateICmpEQ(
                            tagVal, llvm::ConstantInt::get(int64Type, tagIt->second, true), "match.variant.tag");
                        auto payIt = matchedEnum->variantPayloadTypes.find(tv->identifier->name);
                        if (payIt != matchedEnum->variantPayloadTypes.end()) {
                            pendingVariantPayloadTy = payIt->second;
                            for (auto& arg : ctor->arguments) {
                                if (auto* b = dynamic_cast<ast::Identifier*>(arg.get())) {
                                    pendingVariantBindings.push_back(b->name);
                                    pendingVariantBindTypes.push_back(
                                        typeOfNode(b) ? std::shared_ptr<vyb::ast::TypeNode>(typeOfNode(b)->clone().release())
                                                : std::shared_ptr<vyb::ast::TypeNode>());
                                }
                            }
                        }
                    } else {
                        logError(ctor->loc, "Unknown variant '" + tv->identifier->name + "' of enum being matched");
                        isMatch = llvm::ConstantInt::getFalse(*context);
                    }
                } else {
                    isMatch = llvm::ConstantInt::getFalse(*context);
                }
            } else if (matchedEnum && dynamic_cast<ast::Identifier*>(casePattern.get())) {
                // Enum unit-variant pattern: `Unit`.
                auto* pid = static_cast<ast::Identifier*>(casePattern.get());
                auto tagIt = matchedEnum->variantTags.find(pid->name);
                if (tagIt != matchedEnum->variantTags.end()) {
                    // C-like enums are a scalar i64 tag (matchValue is already the
                    // tag); data enums store the tag as field 0 of the struct.
                    llvm::Value* tagVal = matchedEnum->isScalar
                        ? matchValue
                        : builder->CreateExtractValue(matchValue, 0, "enum.tag");
                    isMatch = builder->CreateICmpEQ(
                        tagVal, llvm::ConstantInt::get(int64Type, tagIt->second, true), "match.variant.tag");
                }
            } else {
                // Exact match pattern (literal value)
                // Evaluate the pattern
                casePattern->accept(*this);
                llvm::Value* patternValue = m_currentLLVMValue;
                if (!patternValue) {
                    logError(casePattern->loc, "Failed to evaluate match pattern");
                    m_currentLLVMValue = nullptr;
                    return;
                }

                // Compare the pattern with the match value

                // Handle different pattern types
                if (patternValue->getType()->isIntegerTy() && matchValue->getType()->isIntegerTy()) {
                    // Integer comparison
                    isMatch = builder->CreateICmpEQ(matchValue, patternValue, "match.icmp");
                } else if (patternValue->getType()->isFloatingPointTy() && matchValue->getType()->isFloatingPointTy()) {
                    // Float comparison
                    isMatch = builder->CreateFCmpOEQ(matchValue, patternValue, "match.fcmp");
                } else if (isVybStringStructType(patternValue->getType()) && isVybStringStructType(matchValue->getType())) {
                    // String value comparison
                    isMatch = generateStringComparison(matchValue, patternValue, vyb::TokenType::EQEQ);
                } else {
                    // For more complex types, we'd need custom comparison logic
                    // For now, just do a pointer comparison if both are pointers
                    if (patternValue->getType()->isPointerTy() && matchValue->getType()->isPointerTy()) {
                        isMatch = builder->CreateICmpEQ(
                            builder->CreatePtrToInt(matchValue, llvm::Type::getInt64Ty(*context)),
                            builder->CreatePtrToInt(patternValue, llvm::Type::getInt64Ty(*context)),
                            "match.ptrcmp"
                        );
                    } else {
                        // If we can't compare, assume no match
                        isMatch = llvm::ConstantInt::getFalse(*context);
                        logWarning(casePattern->loc, "Complex pattern matching not fully implemented");
                    }
                }
            }

            // Branch based on match result
            llvm::BasicBlock* nextBlock = (i < node->cases.size() - 1) ? caseBBs[i+1] : defaultBB;
            builder->CreateCondBr(isMatch, caseBodyBBs[i], nextBlock);
        }

        // Generate code for the case body
        builder->SetInsertPoint(caseBodyBBs[i]);
        auto savedCaseNamedValues = namedValues;
        if (pendingStructPattern) {
            bindStructPatternFields(pendingStructPattern, matchValue);
        } else if (pendingVariantPayloadTy && !pendingVariantBindings.empty()) {
            for (size_t fi = 0; fi < pendingVariantBindings.size(); ++fi) {
                const std::string& bname = pendingVariantBindings[fi];
                llvm::Value* fv = extractEnumVariantField(matchValue, pendingVariantPayloadTy, static_cast<unsigned>(fi));
                if (!fv) { logError(casePattern->loc, "Enum variant pattern binding out of range"); break; }
                // #345: the extracted payload aliases data the ENUM owns. This
                // binding introduces a second owner that the generated code
                // reclaims downstream, so take a reference / clone the heap data
                // here; otherwise that reclaim drops a buffer the enum (and every
                // other copy of it) still points at.
                if (fi < pendingVariantBindTypes.size() && pendingVariantBindTypes[fi]) {
                    fv = copyOwnedValueForBinding(fv, pendingVariantBindTypes[fi].get(), fv->getType());
                }
                llvm::AllocaInst* alloca = createEntryBlockAlloca(fv->getType(), bname);
                builder->CreateStore(fv, alloca);
                namedValues[bname] = alloca;
                if (fi < pendingVariantBindTypes.size() && pendingVariantBindTypes[fi]) {
                    valueTypeMap[alloca] = std::shared_ptr<vyb::ast::TypeNode>(pendingVariantBindTypes[fi]->clone().release());
                }
            }
        } else if (!pendingOptionalPayload.empty()) {
            // Optional present arm: bind the payload (struct field 0).
            // Bindings retained in this arm (see the String retain below) must be
            // released when the arm falls through: the binding is arm-scoped, and
            // the scope restore below drops it without emitting its release —
            // every read_at/match-unwrap String leaked one buffer per binding
            // (the GLM chain's 80G registry growth).
            llvm::Value* payload = builder->CreateExtractValue(matchValue, 0, "opt.payload");
            llvm::Value* originalOptPayload = payload;
            // #345's rule applies here too: the extracted payload aliases data
            // the match temp (or the scrutinee's real owner) owns, and this
            // binding's own reclaim would free the same buffers a second time —
            // the GLM prefill's aborting double free (the same block freed by
            // the same JIT'd site twice). Take an owned reference / clone.
            if (pendingOptionalPayloadType) {
                payload = copyOwnedValueForBinding(payload, pendingOptionalPayloadType.get(), payload->getType());
            }
            llvm::AllocaInst* alloca = createEntryBlockAlloca(payload->getType(), pendingOptionalPayload);
            builder->CreateStore(payload, alloca);
            namedValues[pendingOptionalPayload] = alloca;
            if (pendingOptionalPayloadType) {
                valueTypeMap[alloca] = pendingOptionalPayloadType;
                // The extraction is a COPY: the match temp's cleanup owns the
                // original registry refs. A String-typed payload must be
                // retained here, or the temp's cleanup frees the buffer while
                // this binding (and anything moved out of it) still references
                // it — the __vyb_exec_output use-after-free.
                // A Vec of PRIMITIVE SCALARS (Vec<UInt8> and friends): the binding copy owns a plain data buffer.
                // Decided locally from the AST element type -- isPrimitiveScalarElem lives in cgen_ownership.cpp as
                // a file-static, and a Vec<String> payload must NOT come here (its elements need per-element release,
                // which the String path above already handles).
                if (!isVybStringStructType(payload->getType())) {
                    const vyb::ast::TypeNode* vecAst = pendingOptionalPayloadType.get();
                    const vyb::ast::TypeNode* elemAst = vecAst ? vecElementTypeNode(vecAst) : nullptr;
                    if (auto* en = dynamic_cast<const ast::TypeName*>(elemAst)) {
                        std::string ename = en->identifier ? en->identifier->name : "";
                        if (ename == "Int" || ename == "Int8" || ename == "Int16" || ename == "Int32" ||
                            ename == "Int64" || ename == "UInt" || ename == "UInt8" || ename == "UInt16" ||
                            ename == "UInt32" || ename == "UInt64" || ename == "Float" || ename == "Bool") {
                            armOwnedVecBindings.push_back(alloca);
                        }
                    }
                }
                if (isVybStringStructType(payload->getType())) {
                    if (scrutineeIsIoIntrinsic) {
                        // The io-intrinsic scrutinee's buffer is born with refs=1
                        // (registered owned by __vyb_file_read_at) and the match
                        // temp holds exactly that reference: TRANSFER it to this
                        // binding instead of shallow-copy + retain. The binding
                        // still owns that reference, so its arm-exit release
                        // below fires and drops it (the previous skip left the
                        // birth ref unreleased — one leaked buffer per read_at).
                        emitStrSiteMarker(9);
                        // The optional's inner-store retain on the original
                        // buffer has no other release (the io-intrinsic
                        // scrutinee temp's cleanup never fires): drop it here —
                        // the binding above took over the birth ref and the
                        // arm-exit release covers that. Without this the
                        // optional's ref leaks (probe7's remaining 1-ref leak).
                        releaseStringValue(originalOptPayload);
                    } else {
                        emitStrSiteMarker(8);
                        retainStringValue(payload);
                    }
                    armRetainedStringBindings.push_back(alloca);
                }
            }
        }

        // Optional guard clause: after the pattern matches (and destructured
        // fields are bound), evaluate the condition. A false guard falls
        // through to the next case's pattern check.
        if (i < node->guards.size() && node->guards[i]) {
            node->guards[i]->accept(*this);
            llvm::Value* guardValue = m_currentLLVMValue;
            if (!guardValue) {
                logError(node->guards[i]->loc, "Failed to evaluate match arm guard");
            } else {
                if (!guardValue->getType()->isIntegerTy(1)) {
                    guardValue = builder->CreateICmpNE(
                        guardValue,
                        llvm::ConstantInt::get(guardValue->getType(), 0),
                        "match.guard.cmp");
                }
                llvm::BasicBlock* guardPassBB = llvm::BasicBlock::Create(
                    *context, "match.guard.pass." + std::to_string(i), function);
                llvm::BasicBlock* guardNextBB =
                    (i < node->cases.size() - 1) ? caseBBs[i + 1] : defaultBB;
                builder->CreateCondBr(guardValue, guardPassBB, guardNextBB);
                builder->SetInsertPoint(guardPassBB);
            }
        }

        if (caseBody) {
            caseBody->accept(*this);
            // If we are generating a value-returning match expression, store the
            // arm's resulting value into the shared result slot.
            if (resultAlloca && m_currentLLVMValue &&
                !builder->GetInsertBlock()->getTerminator()) {
                storeIntoResultSlot(m_currentLLVMValue, resultAlloca, node->loc);
            }
        }
        // Arm-scoped retained bindings: the optional-payload copies retained on
        // bind (retainStringValue) must be released when the arm falls through.
        // The scope restore below drops the binding without a release, so the
        // retained registry reference leaked one buffer per arm entry.
        if (!builder->GetInsertBlock()->getTerminator()) {
            for (llvm::AllocaInst* ab : armRetainedStringBindings) {
                llvm::Value* v = builder->CreateLoad(ab->getAllocatedType(), ab);
                releaseStringValue(v);
            }
        }
        armRetainedStringBindings.clear();
        // STEP 131: free the arm-scoped Vec<scalar> payload copies. The engine crash that made this look like a
        // double free was actually the STRING case in the match-temp reclaim (a `String?` payload is {ptr,len} and
        // matched the Vec layout test); with that excluded (three-field check) this reclaim is single-owner here
        // because the arm-scoped binding is never registered for scope cleanup.
        if (!builder->GetInsertBlock()->getTerminator() && !std::getenv("VYB_NORECLAIM")) {
            for (llvm::AllocaInst* vb : armOwnedVecBindings) {
                llvm::Value* vv = builder->CreateLoad(vb->getAllocatedType(), vb, "armvec.payload");
                reclaimVecStorage(vv, vb->getAllocatedType(), nullptr, "armvec");
            }
        }
        armOwnedVecBindings.clear();
        // Scoped destructured field bindings per case arm.
        namedValues = std::move(savedCaseNamedValues);

        // Branch to end of match only if the case body doesn't already have a terminator
        if (!builder->GetInsertBlock()->getTerminator()) {
            builder->CreateBr(endMatchBB);
        }
    }

    // Generate code for default case (no match)
    // If there's no wildcard pattern and no match occurs, execution continues (NOP)
    builder->SetInsertPoint(defaultBB);
    m_currentLLVMValue = nullptr;
    // Only branch to endMatchBB if there's no wildcard pattern (which would have caught everything)
    if (!hasWildcard && !builder->GetInsertBlock()->getTerminator()) {
        builder->CreateBr(endMatchBB);
    } else if (hasWildcard && !builder->GetInsertBlock()->getTerminator()) {
        // If there's a wildcard, this block is unreachable, but LLVM still needs a terminator
        builder->CreateUnreachable();
    }

    // Set insertion point to end of match
    // Only add endMatchBB to the function if it has predecessors (i.e., if it's actually used)
    if (!endMatchBB->use_empty()) {
        if (!endMatchBB->getParent()) {
            endMatchBB->insertInto(function);
        }
        builder->SetInsertPoint(endMatchBB);
        // STEP 128: free the owned payload of a `Vec<scalar>?` returned BY AN INTRINSIC and matched here. The #227
        // registration above only fires when typeOfNode() knows the scrutinee's type; for the in-codegen byte-read
        // intrinsics it does not, so the buffer leaked once per call (probe: probe_u8_shapes.vyb shape A). Restricted
        // to the intrinsic scrutinee because that temp is the sole owner -- a variable scrutinee's real owner frees
        // it, and reclaiming here would double-free.
        // The registered cleanup only reclaims when the scrutinee's AST type is an `OptionalType` whose payload is
        // a Vec of scalars. For the in-codegen byte-read intrinsics typeOfNode() yields a type that is NOT an
        // OptionalType (so the cleanup logs `isVecWithMallocData: 0` and frees nothing -- measured), which is why
        // the reclaim is decided on the LLVM layout instead. Skip it only when the cleanup really will do the job,
        // or the payload would be freed twice.
        bool handledByCleanup = false;
        if (matchTmpRegistered) {
            auto tmpIt = valueTypeMap.find(matchTemp);
            if (tmpIt != valueTypeMap.end() && tmpIt->second) {
                // isOptionalScalarVecType is the codegen's own test for "T? whose payload is a Vec of primitive
                // scalars, so the registered cleanup reclaims it" -- and it is the exact condition the cleanup
                // branch uses, so deciding on it cannot disagree with the cleanup.
                handledByCleanup = isOptionalScalarVecType(tmpIt->second.get());
            }
        }
        VYB_CDBG << "DEBUG: match intrinsic scrutinee=" << scrutineeIsIoIntrinsic
                 << " registered=" << matchTmpRegistered << " handledByCleanup=" << handledByCleanup << std::endl;
        if (matchTemp && scrutineeIsIoIntrinsic && !handledByCleanup) {
            VYB_CDBG << "DEBUG: reclaiming match temp optional payload" << std::endl;
            if (auto* tmpSt = llvm::dyn_cast<llvm::StructType>(matchTemp->getAllocatedType())) {
                // The payload must be a VEC ({ptr, len, cap} -- THREE fields), not a String ({ptr, len} -- two).
                // Both optionals match the outer shape, and freeing a String buffer with libc free() corrupts the
                // heap: the engine segfaulted in prefill until this field count was added (STRING payloads are
                // registry-managed and must be released with __vyb_string_release).
                auto* innerSt = llvm::dyn_cast<llvm::StructType>(tmpSt->getElementType(0));
                if (tmpSt->getNumElements() >= 2 && innerSt && innerSt->getNumElements() == 3 &&
                    tmpSt->getElementType(1)->isIntegerTy(1)) {
                    llvm::Value* tmpOpt = builder->CreateLoad(matchTemp->getAllocatedType(), matchTemp,
                                                              "match.tmp.opt");
                    reclaimOptionalScalarVecPayload(tmpOpt, "match.tmp");
                }
            }
        }
    } else {
        // endMatchBB was never actually branched to (all cases returned/broke)
        // Clean it up and don't set insert point to it
        if (endMatchBB->getParent()) {
            endMatchBB->eraseFromParent();
        }
        delete endMatchBB;
        // Leave the builder at the last block that was generated
        // Don't change the insertion point since all paths terminated
    }

    // If this is a value-returning match expression and a real merge point
    // exists, load the stored result. Otherwise (statement form, or every arm
    // returned/broke) the match produces no value.
    // Pop the yield context before producing the final value.
    if (resultAlloca && !yieldContextStack_.empty()) {
        yieldContextStack_.pop_back();
    }

    if (resultAlloca && !endMatchBB->use_empty()) {
        m_currentLLVMValue = builder->CreateLoad(
            resultAlloca->getAllocatedType(), resultAlloca, "match.expr.value");
    } else {
        m_currentLLVMValue = nullptr;
    }
}

void LLVMCodegen::visit(vyb::ast::MatchStatement* node) {
    codegenMatch(node, nullptr);
}

void LLVMCodegen::visit(vyb::ast::AssertStatement* node) {
    // Get the current function
    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Assert statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Create basic blocks for assert checking
    llvm::BasicBlock* assertPassBB = llvm::BasicBlock::Create(*context, "assert.pass", function);
    llvm::BasicBlock* assertFailBB = llvm::BasicBlock::Create(*context, "assert.fail", function);

    // Evaluate the condition
    if (!node->condition) {
        logError(node->loc, "Assert statement missing condition");
        m_currentLLVMValue = nullptr;
        return;
    }

    node->condition->accept(*this);
    llvm::Value* condValue = m_currentLLVMValue;
    if (!condValue) {
        logError(node->condition->loc, "Failed to evaluate assert condition");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Convert condition to boolean if needed
    if (condValue->getType() != llvm::Type::getInt1Ty(*context)) {
        condValue = builder->CreateICmpNE(
            condValue,
            llvm::ConstantInt::get(condValue->getType(), 0),
            "assert.cond"
        );
    }

    // Create conditional branch
    builder->CreateCondBr(condValue, assertPassBB, assertFailBB);

    // Generate assert failure handling
    builder->SetInsertPoint(assertFailBB);

    // Get the message if provided, or create a default one.
    llvm::Value* messageValue;
    if (node->message) {
        node->message->accept(*this);
        messageValue = m_currentLLVMValue;
        if (!messageValue) {
            // Fall back to a default rather than crashing in codegen.
            messageValue = builder->CreateGlobalStringPtr("assertion failed", "assert.msg");
        } else if (messageValue->getType()->isStructTy()) {
            // A Vyb String is { ptr, len }: hand the runtime the byte pointer.
            messageValue = builder->CreateExtractValue(messageValue, 0, "assert.msg.ptr");
        }
        if (!messageValue->getType()->isPointerTy()) {
            // Non-stringifiable message value: use a default.
            messageValue = builder->CreateGlobalStringPtr(
                "Assertion failed at " + node->loc.toString(), "assert.msg");
        }
    } else {
        messageValue = builder->CreateGlobalStringPtr("assertion failed", "assert.msg");
    }

    // Always pass the source location so the runtime can report where.
    llvm::Value* locValue = builder->CreateGlobalStringPtr(
        node->loc.toString(), "assert.loc");

    // __vyb_assert_fail(const char* message, const char* location)
    std::vector<llvm::Type*> handlerParamTypes = {
        llvm::PointerType::get(*context, 0), // message
        llvm::PointerType::get(*context, 0)  // location
    };
    llvm::FunctionType* handlerFuncType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(*context), handlerParamTypes, false);

    // Get or create the assert handler function.
    llvm::Function* assertHandlerFunc = module->getFunction("__vyb_assert_fail");
    if (!assertHandlerFunc) {
        assertHandlerFunc = llvm::Function::Create(handlerFuncType,
            llvm::Function::ExternalLinkage, "__vyb_assert_fail", module.get());
    }

    // Call the handler with the message and location.
    std::vector<llvm::Value*> args = { messageValue, locValue };
    builder->CreateCall(assertHandlerFunc, args);

    // Terminate execution after assertion failure (this will be unreachable in practice)
    builder->CreateUnreachable();

    // Continue normal execution if assertion passes
    builder->SetInsertPoint(assertPassBB);

    // Assert statements don't produce a value
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(ast::YieldStatement* node) {
    // Implementation for YieldStatement
    // Yield temporarily produces a value and suspends execution until the generator is resumed

    if (!getCurrentFunction()) {
        logError(node->loc, "Yield statement outside of function context.");
        m_currentLLVMValue = nullptr;
        return;
    }

    // For a basic implementation, we need to:
    // 1. Evaluate the expression to yield (if any)
    // 2. Save the current state of execution
    // 3. Create a suspension point

    llvm::Value* yieldValue = nullptr;
    if (node->expression) {
        // Visit the expression to get its value
        node->expression->accept(*this);
        yieldValue = m_currentLLVMValue;

        if (!yieldValue) {
            logError(node->expression->loc, "Failed to evaluate yield expression.");
            m_currentLLVMValue = nullptr;
            return;
        }
    } else {
        // If no expression provided, yield 'undefined' or a default value
        yieldValue = llvm::UndefValue::get(llvm::Type::getInt32Ty(*context));
    }

    // For now, we'll create a placeholder implementation that logs the yield
    // In a full implementation, this would involve coroutine transformation
    std::vector<llvm::Type*> paramTypes = { yieldValue->getType() };
    llvm::FunctionType* logYieldType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(*context),
        paramTypes,
        false
    );

    // Create or get the debug function for logging yields
    llvm::Function* logYieldFunc = module->getFunction("__vyb_debug_log_yield");
    if (!logYieldFunc) {
        logYieldFunc = llvm::Function::Create(
            logYieldType,
            llvm::Function::ExternalLinkage,
            "__vyb_debug_log_yield",
            module.get()
        );
    }

    // Call the debug function with our yield value
    std::vector<llvm::Value*> args = { yieldValue };
    builder->CreateCall(logYieldFunc, args);

    logWarning(node->loc, "YieldStatement partially implemented. Full generator functionality requires coroutine support.");

    m_currentLLVMValue = yieldValue;
}

void LLVMCodegen::visit(ast::YieldReturnStatement* node) {
    // Implementation for YieldReturnStatement
    // This represents the final return from a generator function

    if (!getCurrentFunction()) {
        logError(node->loc, "Yield return statement outside of function context.");
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::Value* returnValue = nullptr;
    llvm::Type* returnType = currentFunction->getReturnType();

    if (node->expression) {
        // Visit the expression to get its value
        node->expression->accept(*this);
        returnValue = m_currentLLVMValue;

        if (!returnValue) {
            logError(node->expression->loc, "Failed to evaluate yield return expression.");
            m_currentLLVMValue = nullptr;
            return;
        }

        // Check if the types match
        if (returnValue->getType() != returnType && !returnType->isVoidTy()) {
            // Try to cast the value to the return type
            returnValue = tryCast(returnValue, returnType, node->loc);
            if (!returnValue) {
                logError(node->expression->loc, "Cannot convert yield return value to the function's return type.");
                m_currentLLVMValue = nullptr;
                return;
            }
        }
    } else if (!returnType->isVoidTy()) {
        // No expression provided but non-void return type required
        logError(node->loc, "Yield return statement missing expression for non-void return type.");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Create a function for signaling generator completion
    std::vector<llvm::Type*> paramTypes;
    if (returnValue) {
        paramTypes.push_back(returnValue->getType());
    }

    llvm::FunctionType* completeGenType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(*context),
        paramTypes,
        false
    );

    // Create or get the debug function for generator completion
    llvm::Function* completeGenFunc = module->getFunction("__vyb_debug_complete_generator");
    if (!completeGenFunc) {
        completeGenFunc = llvm::Function::Create(
            completeGenType,
            llvm::Function::ExternalLinkage,
            "__vyb_debug_complete_generator",
            module.get()
        );
    }

    // Call the debug function
    std::vector<llvm::Value*> args;
    if (returnValue) {
        args.push_back(returnValue);
    }
    builder->CreateCall(completeGenFunc, args);

    // Add a normal return statement after the yield return
    if (returnType->isVoidTy()) {
        builder->CreateRetVoid();
    } else if (returnValue) {
        builder->CreateRet(returnValue);
    }

    logWarning(node->loc, "YieldReturnStatement partially implemented. Full generator functionality requires coroutine support.");

    m_currentLLVMValue = returnValue;
}

void LLVMCodegen::visit(ast::ExternStatement* node) {
    // Implementation for ExternStatement to generate LLVM IR for external function declarations

    if (!node->name) {
        logError(node->loc, "External declaration missing name.");
        m_currentLLVMValue = nullptr;
        return;
    }

    std::vector<llvm::Type*> paramTypes;
    for (const auto& paramNode : node->parameters) {
        if (!paramNode.typeNode) {
            logError(paramNode.name->loc, "Parameter '" + paramNode.name->name +
                     "' in external declaration '" + node->name->name + "' is missing a type annotation.");
            m_currentLLVMValue = nullptr;
            return;
        }

        llvm::Type* llvmType = codegenType(paramNode.typeNode.get());
        if (!llvmType) {
            logError(paramNode.name->loc, "Could not determine LLVM type for parameter '" +
                     paramNode.name->name + "' in external declaration '" + node->name->name + "'.");
            m_currentLLVMValue = nullptr;
            return;
        }
        paramTypes.push_back(llvmType);
    }

    llvm::Type* returnType = nullptr;
    if (node->returnType) {
        returnType = codegenType(node->returnType.get());
        if (!returnType) {
            logError(node->loc, "Could not determine LLVM return type for external declaration '" +
                     node->name->name + "'.");
            m_currentLLVMValue = nullptr;
            return;
        }
    } else {
        returnType = llvm::Type::getVoidTy(*context);
    }

    llvm::FunctionType* funcType = llvm::FunctionType::get(returnType, paramTypes, false /*isVarArg*/);

    // Check for existing function
    llvm::Function* func = module->getFunction(node->name->name);
    if (func) {
        if (func->getFunctionType() != funcType) {
            logError(node->loc, "Redeclaration of external function '" + node->name->name +
                     "' with different signature.");
            m_currentLLVMValue = nullptr;
            return;
        }
        // Function already declared with matching signature, nothing more to do
    } else {
        // Create the external function declaration
        func = llvm::Function::Create(funcType, llvm::Function::ExternalLinkage, node->name->name, module.get());

        // Set parameter names for better IR readability
        unsigned idx = 0;
        for (auto &arg : func->args()) {
            if (idx < node->parameters.size()) {
                arg.setName(node->parameters[idx].name->name);
            }
            idx++;
        }
    }

    m_currentLLVMValue = func;
}

// --- Error Handling Codegen Implementations ---

llvm::Value* LLVMCodegen::buildRuntimeErrorFromValue(const std::string& typeName, llvm::Value* errorValue, const SourceLocation& loc) {
    // Wrap an already-evaluated error payload value in a concrete runtime
    // VybError object (the same shape `fail` uses), returning its i8* handle.
    if (!errorValue) {
        return nullptr;
    }

    llvm::DataLayout dataLayout(module.get());
    llvm::Type* payloadType = errorValue->getType();
    uint64_t payloadSize = dataLayout.getTypeAllocSize(payloadType);

    llvm::Value* payloadAlloca = builder->CreateAlloca(payloadType, nullptr, "fail.payload");
    builder->CreateStore(errorValue, payloadAlloca);
    llvm::Value* payloadPtr = builder->CreateBitCast(payloadAlloca, llvm::PointerType::get(*context, 0), "fail.payload.ptr");

    llvm::Function* createErrFn = module->getFunction("__vyb_runtime_create_error_ex");
    if (!createErrFn) {
        llvm::Type* i8PtrTy = llvm::PointerType::get(*context, 0);
        llvm::Type* i64Ty = builder->getInt64Ty();
        llvm::Type* i32Ty = builder->getInt32Ty();
        llvm::Type* destructorTy = llvm::PointerType::get(llvm::FunctionType::get(llvm::Type::getVoidTy(*context), {i8PtrTy}, false), 0);
        llvm::FunctionType* createErrTy = llvm::FunctionType::get(
            i8PtrTy,
            {i8PtrTy, i8PtrTy, i8PtrTy, i64Ty, destructorTy, i8PtrTy, i32Ty, i32Ty},
            false
        );
        createErrFn = llvm::Function::Create(
            createErrTy,
            llvm::Function::ExternalLinkage,
            "__vyb_runtime_create_error_ex",
            module.get()
        );
    }

    llvm::Value* typeNameValue = builder->CreateGlobalStringPtr(typeName, "fail.type_name");
    llvm::Value* nullTypeId = llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0));
    llvm::Value* payloadSizeValue = llvm::ConstantInt::get(builder->getInt64Ty(), payloadSize);
    llvm::Type* destructorTy = createErrFn->getFunctionType()->getParamType(4);
    llvm::Value* nullDestructor = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(destructorTy));
    llvm::Value* fileValue = builder->CreateGlobalStringPtr(loc.filePath, "fail.file");

    return builder->CreateCall(
        createErrFn,
        {
            typeNameValue,
            nullTypeId,
            payloadPtr,
            payloadSizeValue,
            nullDestructor,
            fileValue,
            llvm::ConstantInt::get(builder->getInt32Ty(), loc.line),
            llvm::ConstantInt::get(builder->getInt32Ty(), loc.column)
        },
        "fail.error"
    );
}

void LLVMCodegen::forwardError(llvm::Value* errorPtr, const SourceLocation& loc) {
    // Find the innermost trap that is eligible to catch this error. A trap whose
    // own handler body is being generated is marked disabled, so an error raised
    // inside a handler (via `fail` or `refail`) propagates to the next enclosing
    // trap instead of re-entering the same handler (which once looped for
    // matching error types). A newly nested block's own trap is enabled, so inner
    // errors are caught there first, preserving normal nesting.
    if (!errorPtr) {
        return;
    }

    int target = (int)trapStack.size() - 1;
    while (target >= 0 && trapStack[(size_t)target].disabled) {
        target--;
    }

    if (target >= 0) {
        // Store the error pointer in the selected trap's error slot and jump
        // to its landing pad.
        TrapContext& trap = trapStack[(size_t)target];
        builder->CreateStore(errorPtr, trap.errorSlot);
        builder->CreateBr(trap.landingPad);
        m_currentLLVMValue = nullptr;
        return;
    }

    // No enabled trap in scope: either there is no trap at all, or every
    // enclosing trap's handler is still on the stack. Propagate like the
    // untrapped case.
    if ((currentFunctionAST && nodeNeedsErrorReturn(currentFunctionAST)) || m_currentFunctionFailable) {
        // The error is leaving this frame, so the frame's owned locals unwind exactly
        // the way a `return` unwinds them. Without this the cleanup IR the normal exit
        // emits is skipped on the fail path and every owned local of the failing frame
        // leaks: a `Vec<String>` local in a function that `fail`s leaked one 64 B
        // buffer per propagated fail (probe before the fix: 1600 B / 25 allocs, clean
        // after). Exit down to the function baseline so the cleanup IR lands in this
        // branch's own blocks before the error return, then restore the stack so
        // sibling/continuation paths still see those scopes (the same discipline
        // exitToFunctionBaseline uses for `return`).
        exitToFunctionBaseline();
        emitPropagatingErrorReturn(errorPtr);
    } else {
        llvm::Function* untrappedFn = getVybUntrappedErrorFunction();
        builder->CreateCall(untrappedFn, {errorPtr});
        builder->CreateUnreachable();
    }

    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::FailStatement* node) {
    // Generate:
    // 1. Evaluate error expression
    // 2. Wrap it in a runtime VybError object
    // 3. Forward to the innermost eligible trap (or propagate / untrapped)
    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Fail statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    if (!node->error) {
        logError(node->loc, "Fail statement missing error expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    node->error->accept(*this);
    llvm::Value* errorValue = m_currentLLVMValue;
    if (!errorValue) {
        logError(node->loc, "Error expression evaluated to null");
        m_currentLLVMValue = nullptr;
        return;
    }

    std::string typeName;
    if (node->errorType) {
        typeName = node->errorType->toString();
    } else if (node->error && typeOfNode(node->error)) {
        typeName = typeOfNode(node->error)->toString();
    } else if (errorValue->getType()->isIntegerTy(1)) {
        typeName = "Bool";
    } else if (errorValue->getType()->isIntegerTy()) {
        typeName = "Int";
    } else if (errorValue->getType()->isFloatingPointTy()) {
        typeName = "Float";
    }
    if (typeName.empty()) {
        typeName = "Error";
    }

    llvm::Value* errorPtr = buildRuntimeErrorFromValue(typeName, errorValue, node->loc);
    forwardError(errorPtr, node->loc);
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::TrapClause* node) {
    // TODO: Phase 1 implementation
    // TrapClause is not directly visited - it's processed as part of block expression
    // with trap clauses. The block codegen will:
    // 1. Set up landing pads for exception handling
    // 2. Generate type checks for each trap clause
    // 3. Jump to appropriate handler or continue unwinding

    logError(node->loc, "TrapClause should not be visited directly");
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::EnsureClause* node) {
    // TODO: Phase 1 implementation
    // EnsureClause is not directly visited - it's processed as part of block expression
    // The block codegen will:
    // 1. Register cleanup handlers in scope
    // 2. Generate cleanup code in landing pads
    // 3. Ensure cleanup runs on both success and failure paths

    logError(node->loc, "EnsureClause should not be visited directly");
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::RefailStatement* node) {
    // Two forms:
    //   refail                          re-raise the exact caught error, untouched
    //   refail NewError { cause = e }   build a NEW error that wraps/transforms the
    //                                   caught `e`, then raise it
    // Both forward past the current (disabled) handler to the next eligible trap,
    // or propagate out of the frame when no enclosing trap is present.
    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Refail statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Semantic analysis should have ensured we're inside a trap clause
    if (trapStack.empty()) {
        logError(node->loc, "Refail outside trap context (should be caught by semantic analysis)");
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::Value* errorToRefail = nullptr;

    if (node->wrappedError) {
        // Wrapped form: build a new runtime VybError from the wrapping value
        // (typically a struct carrying the caught error, e.g. cause = e).
        node->wrappedError->accept(*this);
        llvm::Value* wrappedValue = m_currentLLVMValue;
        if (!wrappedValue) {
            logError(node->loc, "Refail wrapped error expression evaluated to null");
            m_currentLLVMValue = nullptr;
            return;
        }

        std::string typeName;
        if (typeOfNode(node->wrappedError)) {
            typeName = typeOfNode(node->wrappedError)->toString();
        } else if (wrappedValue->getType()->isIntegerTy(1)) {
            typeName = "Bool";
        } else if (wrappedValue->getType()->isIntegerTy()) {
            typeName = "Int";
        } else if (wrappedValue->getType()->isFloatingPointTy()) {
            typeName = "Float";
        }
        if (typeName.empty()) {
            typeName = "Error";
        }

        errorToRefail = buildRuntimeErrorFromValue(typeName, wrappedValue, node->loc);
    } else {
        // Bare form: forward the exact caught error (load from the innermost
        // trap's error slot, which holds the error this handler caught).
        TrapContext& currentTrap = trapStack.back();
        llvm::Type* errorType = llvm::PointerType::get(*context, 0);
        errorToRefail = builder->CreateLoad(errorType, currentTrap.errorSlot, "refail_error");

        // Ownership of the caught error object transfers to the next handler
        // (or out of this frame); the handler-exit free must be suppressed so
        // the re-raised error is not freed underneath the refail.
        currentTrap.errorHandedOff = true;
    }

    if (!errorToRefail) {
        logError(node->loc, "Refail error value is null");
        m_currentLLVMValue = nullptr;
        return;
    }

    forwardError(errorToRefail, node->loc);
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::PanicStatement* node) {
    // Generate:
    // 1. Evaluate panic message
    // 2. Call __vyb_runtime_panic(message)
    // 3. Mark as noreturn with unreachable

    llvm::Function* function = getCurrentFunction();
    if (!function) {
        logError(node->loc, "Panic statement outside function context");
        m_currentLLVMValue = nullptr;
        return;
    }

    if (!node->message) {
        logError(node->loc, "Panic statement missing message");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate panic message (should be a String)
    node->message->accept(*this);
    llvm::Value* messageValue = m_currentLLVMValue;

    if (!messageValue) {
        logError(node->loc, "Panic message evaluated to null");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get or create the panic runtime function
    llvm::Function* panicFn = getVybPanicFunction();

    // Extract the char* pointer from the String struct
    // String literals in Vyb are { ptr, i64 } structs
    llvm::Value* messageStr = messageValue;

    if (messageValue->getType()->isStructTy()) {
        // Extract field 0 (the char* pointer) from the String struct
        messageStr = builder->CreateExtractValue(messageValue, 0, "panic_str_ptr");
    } else if (messageValue->getType()->isPointerTy()) {
        // If it's a pointer to a struct, load and extract
        llvm::Value* loadedValue = builder->CreateLoad(stringType, messageValue, "panic_str_load");
        messageStr = builder->CreateExtractValue(loadedValue, 0, "panic_str_ptr");
    }

    // Call panic function (noreturn)
    builder->CreateCall(panicFn, {messageStr});

    // Mark as unreachable - execution never continues after panic
    builder->CreateUnreachable();

    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::ExitStatement* node) {
    // Generate: call void @exit(i32 code) then unreachable
    if (!node->code) {
        logError(node->loc, "exit statement missing exit code expression");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the exit code expression
    node->code->accept(*this);
    llvm::Value* codeValue = m_currentLLVMValue;

    if (!codeValue) {
        logError(node->loc, "exit code expression evaluated to null");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Convert to i32 (standard exit code type)
    llvm::Value* code32 = builder->CreateTruncOrBitCast(codeValue, llvm::Type::getInt32Ty(*context), "exit.code");

    // Declare or get @exit(i32) -> void (noreturn C standard library function)
    llvm::Function* exitFn = module->getFunction("exit");
    if (!exitFn) {
        llvm::FunctionType* exitFnType = llvm::FunctionType::get(
            llvm::Type::getVoidTy(*context), {llvm::Type::getInt32Ty(*context)}, false);
        exitFn = llvm::Function::Create(
            exitFnType, llvm::Function::ExternalLinkage, "exit", module.get());
        exitFn->addFnAttr(llvm::Attribute::NoReturn);
    }

    builder->CreateCall(exitFn, {code32});
    builder->CreateUnreachable();

    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::visit(vyb::ast::DeferStatement* node) {
    // DeferStatement: register the statement to run at function exit
    if (m_deferStack.empty()) {
        // No active defer scope - shouldn't happen inside a function body
        return;
    }
    // Add to the current defer scope (innermost)
    if (node->statement) {
        m_deferStack.back().push_back(node->statement.get());
    }
}



void LLVMCodegen::visit(vyb::ast::TupleDestructureAssignment* node) {
    // TupleDestructureAssignment: x, y = expr
    // RHS produces a struct value (from SequenceExpression codegen).
    // Extract each element and store to the corresponding variable's alloca.
    
    // Evaluate RHS - this produces a struct LLVM value
    node->expression->accept(*this);
    llvm::Value* structVal = m_currentLLVMValue;
    
    if (!structVal) {
        logError(node->loc, "Tuple destructure RHS produced no value");
        return;
    }
    
    // Get the struct type from the value
    llvm::StructType* structType = llvm::cast<llvm::StructType>(structVal->getType());
    
    if (structType->getNumElements() != node->identifiers.size()) {
        logError(node->loc, "Tuple destructure: expected " + std::to_string(node->identifiers.size()) +
                 " elements but RHS struct has " + std::to_string(structType->getNumElements()) + " elements");
        return;
    }
    
    // For each identifier, extract the corresponding element and store to its alloca.
    // Allocas are always created in the function's ENTRY block (via
    // createEntryBlockAlloca) rather than at the current insertion point, so a
    // destructure inside a loop or conditional never yields an alloca that fails
    // to dominate its uses. Each name gets a fresh entry alloca and is (re)bound
    // in both the ordinary scope map and m_currentFunctionNamedValues; this also
    // avoids ever reusing an alloca that belongs to an earlier function (the map
    // used to be shared across functions, which produced "Instruction does not
    // dominate all uses!" when a later function reused an earlier one's alloca).
    for (size_t i = 0; i < node->identifiers.size(); ++i) {
        std::string varName = node->identifiers[i]->name;
        llvm::Type* elemType = structType->getElementType(static_cast<unsigned>(i));
        llvm::AllocaInst* alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
            createEntryBlockAlloca(currentFunction, varName, elemType));
        if (!alloca) {
            logError(node->loc, "Tuple destructure: failed to create entry alloca for '" + varName + "'");
            m_currentLLVMValue = nullptr;
            return;
        }
        namedValues[varName] = alloca;
        m_currentFunctionNamedValues[varName] = alloca;

        // Extract element i from the struct
        llvm::Value* elemVal = builder->CreateExtractValue(structVal, {static_cast<unsigned>(i)},
                                                           ("tuple_elem_" + std::to_string(i)).c_str());

        // Store to the variable's alloca
        builder->CreateStore(elemVal, alloca);
    }

    m_currentLLVMValue = nullptr;
}

llvm::Value* LLVMCodegen::serializeMainReturnJson(llvm::Value* value,
                                                  const vyb::ast::TypeNode* astType,
                                                  llvm::Type* llvmType,
                                                  SourceLocation loc) {
    if (!value || !llvmType) return nullptr;

    auto declFn = [&](const std::string& name, llvm::FunctionType* ft) -> llvm::Function* {
        llvm::Function* f = module->getFunction(name);
        if (!f) f = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, module.get());
        return f;
    };

    // A `lit(...)` component arrives as an already-serialized raw JSON C string
    // (i8*), while the declared element type still describes the value's Vyb type
    // (Int, String, ...). Return the raw pointer verbatim -- lit()'s contract is
    // exactly "emit the already-serialized JSON with no escaping and no quotes" --
    // instead of coercing it to the declared type, which is what asserted:
    // CreateSExtOrTrunc on an i8* (#427 defect 8) and a GEP/ExtractValue into a
    // non-aggregate pointer. A genuine String value is a { i8*, i64 } struct and a
    // Vec value a { ptr, i64, i64 } struct, so a BARE pointer here is always an
    // already-serialized fragment.
    if (value->getType()->isPointerTy() && !llvmType->isPointerTy()) {
        return value;
    }

    // Vec<T>: emit a JSON array by walking { data, size }; each element is
    // serialized recursively from its AST type, so Vec<Vec<T>> and Vec<Struct>
    // both come out as nested JSON instead of `null` (#375).
    if (astType && isVecTypeNode(astType) && llvmType->isStructTy() && isVecStructType(llvmType) &&
        llvm::cast<llvm::StructType>(llvmType)->getNumElements() >= 2) {
        const vyb::ast::TypeNode* elemAst = vecElementTypeNode(astType);
        llvm::Type* elemLLVM = elemAst
            ? codegenType(const_cast<vyb::ast::TypeNode*>(elemAst)) : nullptr;
        if (elemAst && elemLLVM) {
            llvm::DataLayout dl(module.get());
            uint64_t stride = dl.getTypeAllocSize(elemLLVM);
            llvm::Value* dataPtr = builder->CreateExtractValue(value, 0, "json.vec.data");
            llvm::Value* len = builder->CreateExtractValue(value, 1, "json.vec.len");
            llvm::Value* outVar = builder->CreateAlloca(int8PtrType, nullptr, "json.vec.out");
            builder->CreateStore(builder->CreateGlobalStringPtr("["), outVar);

            llvm::BasicBlock* headBB = llvm::BasicBlock::Create(*context, "json.vec.head", currentFunction);
            llvm::BasicBlock* bodyBB = llvm::BasicBlock::Create(*context, "json.vec.body", currentFunction);
            llvm::BasicBlock* incBB  = llvm::BasicBlock::Create(*context, "json.vec.inc", currentFunction);
            llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(*context, "json.vec.done", currentFunction);
            llvm::Value* idxVar = builder->CreateAlloca(int64Type, nullptr, "json.vec.i");
            builder->CreateStore(llvm::ConstantInt::get(int64Type, 0), idxVar);
            builder->CreateBr(headBB);

            builder->SetInsertPoint(headBB);
            llvm::Value* idx = builder->CreateLoad(int64Type, idxVar, "json.vec.cur");
            builder->CreateCondBr(builder->CreateICmpULT(idx, len, "json.vec.cmp"), bodyBB, doneBB);

            builder->SetInsertPoint(bodyBB);
            llvm::Value* off = builder->CreateMul(
                idx, llvm::ConstantInt::get(int64Type, stride), "json.vec.off");
            llvm::Value* elemPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, off,
                                                     "json.vec.elem.p");
            llvm::Value* elem = builder->CreateLoad(elemLLVM, elemPtr, "json.vec.elem");
            llvm::Value* elemJson = serializeMainReturnJson(elem, elemAst, elemLLVM, loc);
            if (!elemJson) elemJson = builder->CreateGlobalStringPtr("null");
            // The recursive call may leave the builder in one of its own blocks.
            if (builder->GetInsertBlock() && !builder->GetInsertBlock()->getTerminator()) {
                llvm::Value* acc = builder->CreateLoad(int8PtrType, outVar, "json.vec.acc");
                llvm::Value* sep = builder->CreateSelect(
                    builder->CreateICmpNE(idx, llvm::ConstantInt::get(int64Type, 0), "json.vec.first"),
                    builder->CreateGlobalStringPtr(", "),
                    builder->CreateGlobalStringPtr(""), "json.vec.sep");
                if (llvm::Value* withSep = generateStringConcatenation(acc, sep, loc)) acc = withSep;
                if (llvm::Value* withElem = generateStringConcatenation(acc, elemJson, loc)) acc = withElem;
                builder->CreateStore(acc, outVar);
            }
            builder->CreateBr(incBB);

            builder->SetInsertPoint(incBB);
            builder->CreateStore(
                builder->CreateAdd(idx, llvm::ConstantInt::get(int64Type, 1), "json.vec.next"), idxVar);
            builder->CreateBr(headBB);

            builder->SetInsertPoint(doneBB);
            llvm::Value* acc = builder->CreateLoad(int8PtrType, outVar, "json.vec.final");
            return generateStringConcatenation(acc, builder->CreateGlobalStringPtr("]"), loc);
        }
    }

    // String: JSON string literal.
    if (llvmType->isStructTy() && isVybStringStructType(llvmType)) {
        llvm::Value* p = builder->CreateExtractValue(value, 0, "json.str.ptr");
        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int8PtrType}, false);
        return builder->CreateCall(declFn("__vyb_json_escape_string", ft), {p}, "json.str");
    }

    // Named user struct: the metadata-driven serializer emits a JSON object with
    // the struct's own field names (Vec/nested fields included).
    if (astType && llvmType->isStructTy() && isKnownStructTypeNode(astType)) {
        llvm::Value* serialized = generateToStringCall(
            value, llvmType, const_cast<vyb::ast::TypeNode*>(astType), loc);
        if (serialized && serialized->getType()->isStructTy()) {
            return builder->CreateExtractValue(serialized, 0, "json.struct.data");
        }
        return nullptr;
    }

    if (llvmType->isIntegerTy(1)) {
        llvm::Value* boolVal = builder->CreateICmpNE(value, llvm::ConstantInt::get(int1Type, 0),
                                                    "json.bool.v");
        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int1Type}, false);
        return builder->CreateCall(declFn("__vyb_bool_to_string", ft), {boolVal}, "json.bool");
    }
    if (llvmType->isIntegerTy()) {
        llvm::Value* i64Val = builder->CreateSExtOrTrunc(value, int64Type, "json.int.v");
        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {int64Type}, false);
        return builder->CreateCall(declFn("__vyb_int_to_string", ft), {i64Val}, "json.int");
    }
    if (llvmType->isFloatTy() || llvmType->isDoubleTy()) {
        llvm::Value* dblVal = llvmType->isFloatTy()
            ? builder->CreateFPExt(value, doubleType, "json.float.v") : value;
        llvm::FunctionType* ft = llvm::FunctionType::get(int8PtrType, {doubleType}, false);
        return builder->CreateCall(declFn("__vyb_float_to_string", ft), {dblVal}, "json.float");
    }

    return nullptr;
}

}  // namespace vyb
