// SPDX-License-Identifier: Apache-2.0

#include "vyb/vre/llvm/codegen.hpp"
#include "vyb/vre/llvm/cgen_internal.hpp"
#include "vyb/parser/ast.hpp"
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/DerivedTypes.h>

namespace vyb {

void LLVMCodegen::handleVecMethod(vyb::ast::CallExpression* node, const std::string& objectName, const std::string& methodName) {
    // Look up the Vec object in namedValues
    auto it = namedValues.find(objectName);
    if (it == namedValues.end()) {
        logError(node->loc, "Undefined Vec variable: " + objectName);
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::Value* vecPtr = it->second;

    // Ensure it's the Vec struct type: { ptr, size, capacity }
    llvm::Type* vecPtrType = vecPtr->getType();
    if (!vecPtrType->isPointerTy()) {
        logError(node->loc, "Vec variable is not a pointer type");
        m_currentLLVMValue = nullptr;
        return;
    }

    // For opaque pointers in newer LLVM, we need to get the type differently
    // Assume it's the Vec struct type: { ptr, i64, i64 }
    std::vector<llvm::Type*> vecFields = {
        llvm::PointerType::get(*context, 0), // ptr to elements
        llvm::Type::getInt64Ty(*context),    // size
        llvm::Type::getInt64Ty(*context)     // capacity
    };
    llvm::Type* vecStructType = llvm::StructType::get(*context, vecFields, false);
    // Struct type validation is handled by the type construction above

    if (methodName == "push") {
        handleVecPush(node, vecPtr, vecStructType);
    } else if (methodName == "pop") {
        handleVecPop(node, vecPtr, vecStructType);
    } else if (methodName == "len") {
        handleVecLen(node, vecPtr, vecStructType);
    } else if (methodName == "get") {
        handleVecGet(node, vecPtr, vecStructType);
    } else if (methodName == "last" || methodName == "peek") {
        handleVecLast(node, vecPtr, vecStructType);
    } else if (methodName == "set") {
        handleVecSet(node, vecPtr, vecStructType);
    } else if (methodName == "push_array") {
        handleVecPushArray(node, vecPtr, vecStructType);
    } else if (methodName == "to_array") {
        handleVecToArray(node, vecPtr, vecStructType);
    } else if (methodName == "clear") {
        handleVecClear(node, vecPtr, vecStructType);
    } else if (methodName == "is_empty") {
        handleVecIsEmpty(node, vecPtr, vecStructType);
    } else if (methodName == "capacity") {
        handleVecCapacity(node, vecPtr, vecStructType);
    } else if (methodName == "concat") {
        handleVecConcat(node, vecPtr, vecStructType);
    } else if (methodName == "contains") {
        handleVecContains(node, vecPtr, vecStructType);
    } else if (methodName == "remove_at" || methodName == "remove") {
        handleVecRemoveAt(node, vecPtr, vecStructType);
    } else if (methodName == "resize") {
        handleVecResize(node, vecPtr, vecStructType);
    } else if (methodName == "get_array") {
        handleVecGetArray(node, vecPtr, vecStructType);
    } else if (methodName == "get_vec") {
        handleVecGetVec(node, vecPtr, vecStructType);
    } else if (methodName == "slice") {
        handleVecSlice(node, vecPtr, vecStructType);
    } else {
        logError(node->loc, "Unknown Vec method: " + methodName);
        m_currentLLVMValue = nullptr;
    }
}

// #281: the element stride must come from the Vec's *declared* element type.
// A `Vec<UInt8>` stores 1-byte elements, but a pushed integer literal evaluates
// as i64; taking the stride from the value laid elements 8 bytes apart while
// get/set stride by the declared type -- right length, garbage contents.
llvm::Type* LLVMCodegen::vecElementTypeFromReceiver(vyb::ast::CallExpression* node) {
    auto* elemNode = vecElementNodeFromReceiver(node);
    if (!elemNode) return nullptr;
    return codegenType(elemNode);
}

vyb::ast::TypeNode* LLVMCodegen::vecElementNodeFromReceiver(vyb::ast::CallExpression* node) {
    if (!node) return nullptr;
    auto* callee = dynamic_cast<vyb::ast::MemberExpression*>(node->callee.get());
    if (!callee) return nullptr;
    auto recvType = typeOfNode(callee->object.get());
    if (!recvType) return nullptr;
    if (auto* vecTy = dynamic_cast<vyb::ast::VecType*>(recvType.get())) {
        if (!vecTy->elementType) return nullptr;
        return vecTy->elementType.get();
    }
    // #468: the receiver may be a by-reference borrow of the Vec rather than a
    // `VecType` node -- e.g. `VecIter<T>::next` reads `self.data.get(i)` where
    // `self.data` is typed `their<Vec<T>>`. The ownership wrapper is a TypeName,
    // so the `VecType` cast above misses and the element type (and therefore the
    // owned-handle retain in `handleVecGet`) was never found inside a
    // monomorphized generic body. Unwrap the borrow before giving up.
    if (vyb::ast::TypeNode* inner = borrowedVecInnerNode(recvType.get())) {
        return const_cast<vyb::ast::TypeNode*>(vecElementTypeNode(inner));
    }
    return nullptr;
}

// #284: a `Vec` element stored into another Vec must own its own buffer. The old
// code memcpy'd the struct, so the outer slot and the source binding shared one
// inner buffer: when the source was reclaimed at scope exit the outer element
// pointed at freed memory (silent garbage) and the buffer could be freed twice.
// Clone the payload into a fresh allocation of capacity * inner element size.
llvm::Value* LLVMCodegen::deepCopyVecElement(llvm::Value* vecVal, llvm::Type* vecStructTy,
                                             uint64_t innerSizeBytes) {
    if (!vecVal || !vecStructTy || innerSizeBytes == 0) return vecVal;
    uint64_t innerSize = innerSizeBytes;

    llvm::Value* data = builder->CreateExtractValue(vecVal, 0, "nestedvec.data");
    llvm::Value* len = builder->CreateExtractValue(vecVal, 1, "nestedvec.len");
    llvm::Value* cap = builder->CreateExtractValue(vecVal, 2, "nestedvec.cap");

    llvm::Value* slotCount = builder->CreateSelect(
        builder->CreateICmpUGT(cap, len), cap, len, "nestedvec.slots");
    llvm::Value* bytes = builder->CreateMul(
        slotCount, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), innerSize),
        "nestedvec.bytes");

    llvm::FunctionType* mallocType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0), {llvm::Type::getInt64Ty(*context)}, false);
    llvm::Function* mallocFunc = module->getFunction("malloc");
    if (!mallocFunc) {
        mallocFunc = llvm::Function::Create(mallocType, llvm::Function::ExternalLinkage,
                                            "malloc", module.get());
    }
    llvm::Value* fresh = builder->CreateCall(mallocFunc, {bytes}, "nestedvec.fresh");

    llvm::FunctionType* memcpyType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::PointerType::get(*context, 0), llvm::PointerType::get(*context, 0),
         llvm::Type::getInt64Ty(*context)},
        false);
    llvm::Function* memcpyFunc = module->getFunction("memcpy");
    if (!memcpyFunc) {
        memcpyFunc = llvm::Function::Create(memcpyType, llvm::Function::ExternalLinkage,
                                            "memcpy", module.get());
    }
    builder->CreateCall(memcpyFunc, {fresh, data, bytes});

    llvm::Value* out = llvm::UndefValue::get(vecStructTy);
    out = builder->CreateInsertValue(out, fresh, 0, "nestedvec.ptr");
    out = builder->CreateInsertValue(out, len, 1, "nestedvec.slen");
    out = builder->CreateInsertValue(out, slotCount, 2, "nestedvec.scap");
    return out;
}

// #284: the byte stride of ONE element inside a Vec whose element type is named
// `typeName`. Expression types reach codegen as names ("Vec<Int>", "UInt8",
// "String") rather than as VecType nodes, so where no VecType is available the
// stride has to come from the name. Widths follow the LLVM types in
// cgen_types.cpp; a nested Vec is its { ptr, i64, i64 } header (24 bytes) and an
// ownership wrapper is a single pointer (8). Unrecognised names fall back to 8.
uint64_t LLVMCodegen::elementStrideForTypeName(const std::string& typeName) {
    std::string inner = typeName;
    size_t lt = typeName.find('<');
    if (lt != std::string::npos) {
        size_t gt = typeName.rfind('>');
        if (gt != std::string::npos && gt > lt + 1) {
            inner = typeName.substr(lt + 1, gt - lt - 1);
        }
    }
    if (inner.rfind("Vec<", 0) == 0) return 24;   // further nesting: header struct
    if (inner.rfind("my<", 0) == 0) return 8;     // owned pointer
    if (inner.rfind("their<", 0) == 0) return 8;  // borrowed pointer
    if (inner == "Int" || inner == "UInt64" || inner == "Float" ||
        inner == "Type" || inner == "u64" || inner == "f64" || inner == "CDouble") {
        return 8;
    }
    if (inner == "UInt32" || inner == "Float32" || inner == "Rune" ||
        inner == "u32" || inner == "f32" || inner == "CFloat" ||
        inner == "CInt" || inner == "CUInt") {
        return 4;
    }
    if (inner == "UInt16" || inner == "u16" || inner == "CUShort") return 2;
    if (inner == "UInt8" || inner == "u8" || inner == "Char" ||
        inner == "Bool" || inner == "CUChar") {
        return 1;
    }
    if (inner == "String") return 16;             // { ptr, i64 }
    return 8;
}

// #297: a borrow of a Vec (`their<Vec<T>>`) lowers to a bare pointer, so the inner
// Vec type has to be read off the AST wrapper -- the LLVM type alone cannot say
// what is borrowed. `get` on a `Vec<Vec<T>>` slot carries such a type (semantic.cpp
// vecGetResultType), and the value in flight is the address of the slot's
// { ptr, i64, i64 } header. Returns the inner Vec TypeNode, else nullptr.
vyb::ast::TypeNode* LLVMCodegen::borrowedVecInnerNode(const vyb::ast::TypeNode* tn) {
    if (!tn) return nullptr;
    auto* name = dynamic_cast<const vyb::ast::TypeName*>(tn);
    if (!name || !name->identifier || name->identifier->name != "their") return nullptr;
    if (name->genericArgs.size() != 1) return nullptr;
    vyb::ast::TypeNode* inner = name->genericArgs[0].get();
    if (!inner) return nullptr;
    if (dynamic_cast<vyb::ast::VecType*>(inner)) return inner;
    if (auto* innerName = dynamic_cast<vyb::ast::TypeName*>(inner)) {
        if (innerName->identifier && innerName->identifier->name == "Vec") return inner;
    }
    return nullptr;
}

void LLVMCodegen::handleVecPush(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::push expects exactly 1 argument");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the argument to push
    node->arguments[0]->accept(*this);
    llvm::Value* valueToAdd = m_currentLLVMValue;
    if (!valueToAdd) {
        logError(node->loc, "Failed to evaluate argument for Vec::push");
        return;
    }

    // Store a String element in one canonical form. A raw `char*` (e.g. the
    // direct result of `__vyb_string_concat` / `__vyb_int_to_string`) is wrapped
    // into the 16-byte { ptr, i64 } String struct so every Vec<String> element
    // shares the same layout (get/set/clear all stride by that struct).
    // #427 defects 6/7: an `our<T>`/`mild<T>` slot element IS an opaque pointer, so
    // the String canonicalization below -- which wraps ANY `i8*` into a `{ ptr, i64 }`
    // struct and calls strlen() on it -- must not touch it. It stored a bogus
    // 16-byte String in an 8-byte handle slot and read past the control block.
    const vyb::ast::TypeNode* pushedAst = typeOfNode(node->arguments[0]).get();
    llvm::Type* elementType = vecElementTypeFromReceiver(node);
    // The ownership decision keys on the SLOT's element type, not the pushed
    // expression's: inside a monomorphized generic body (`VecHigherOps::filter` does
    // `out.push(self.get(i))`) the argument is still typed `T` while the slot is
    // already `mild<A>`. The retain below and the reclaim in reclaimVecStorage must ask
    // the same question from the same source, or the weak count goes negative instead of
    // balancing (measured: a crash in JIT teardown from the corrupted heap).
    const vyb::ast::TypeNode* elemAstForOwnership = vecElementNodeFromReceiver(node);
    if (!elemAstForOwnership) elemAstForOwnership = pushedAst;
    const bool pushSlotIsWeakHandle = elementTypeIsMildHandle(elemAstForOwnership);
    // #427: an `our<T>` element is a bare pointer too (the comment on the `set` site already
    // named both wrappers); String-wrapping it stored 16 bytes into an 8-byte slot.
    if (!pushSlotIsWeakHandle && !elementTypeIsOwnedHandle(elemAstForOwnership)) {
        valueToAdd = normalizeVecStringElement(valueToAdd);
    }

    // Get the element type: prefer the Vec's *declared* element type (#281), so
    // a `Vec<UInt8>` strides by 1 byte and not by the pushed value's i64 width.
    if (!elementType) elementType = valueToAdd->getType();

    // Coerce an integer value to the element width (an Int literal is i64; a
    // UInt8 slot is i8) so the store matches the slot the accessors read.
    if (elementType && valueToAdd->getType() != elementType &&
        elementType->isIntegerTy() && valueToAdd->getType()->isIntegerTy()) {
        valueToAdd = builder->CreateIntCast(valueToAdd, elementType, /*isSigned=*/false,
                                            "vec.push.coerce");
    }

    // The Vec slot will hold its own reference to a pushed String binding. A
    // freshly-created String (concat / to_string / a String-returning call)
    // hands its single owned reference to the Vec as-is; any other (borrowed)
    // source must be retained (+1) so the element outlives the producing scope.
    if (elementType && isVybStringStructType(elementType) &&
        !exprIsStringTransfer(node->arguments[0].get())) {
        emitStrSiteMarker(9);
        retainStringValue(valueToAdd);
    }

    // #439 / #427 defects 6/7: a closure element's environment and an `our`/`mild`
    // element's control block are reference counted, so the slot must own a
    // reference of its own (the pushed value may be a fresh literal/handle at count
    // 0/1, or a binding that releases on scope exit). reclaimVecStorage drops
    // exactly this one when the Vec is reclaimed.
    retainElementRef(valueToAdd, elementType, elemAstForOwnership, pushSlotIsWeakHandle,
                     nullptr);
    // #427 defects 6/7: the slot just took its OWN weak count, so a fresh `soft(...)`
    // argument must drop the one it was created with. The generic call path does this
    // for a fresh `mild` temp (`freshOwningCallArgKind() == 2`); a Vec method call
    // does not run that machinery, which stranded the count and kept the control block
    // (and its object) alive forever.
    if (freshOwningCallArgKind(node->arguments[0].get()) == 2 ||
        argIsWeakHandleAccessorTemp(node->arguments[0].get())) {
        releaseMildControlBlock(valueToAdd, "vec.push.temparg.mild");
    }
    // #427/#451: the same rule one reference kind over. A fresh `our(...)` argument is kind 1
    // (the owned case); the slot now retains it, so the temporary's own reference must be
    // dropped here or every such push strands one control block (measured: 24 B per push,
    // invisible to the JIT suite).
    if (freshOwningCallArgKind(node->arguments[0].get()) == 1 &&
        elementTypeIsOwnedHandle(elemAstForOwnership)) {
        releaseOurControlBlock(valueToAdd, "vec.push.temparg.our", elemAstForOwnership,
                               elementType);
    }

    // Calculate the actual element size using DataLayout
    llvm::DataLayout dataLayout(module.get());
    uint64_t elementSizeBytes = dataLayout.getTypeAllocSize(elementType);

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* capFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 2, "vec.cap_ptr");

    // Load current size and capacity
    llvm::Value* currentSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.current_size");
    llvm::Value* currentCap = builder->CreateLoad(llvm::Type::getInt64Ty(*context), capFieldPtr, "vec.current_cap");
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");

    // Check if we need to allocate/grow
    llvm::Value* needsAlloc = builder->CreateICmpEQ(currentCap, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), "vec.needs_alloc");
    llvm::Value* needsGrow = builder->CreateICmpEQ(currentSize, currentCap, "vec.needs_grow");
    llvm::Value* needsRealloc = builder->CreateOr(needsAlloc, needsGrow, "vec.needs_realloc");

    llvm::BasicBlock* entryBlock = builder->GetInsertBlock();
    llvm::BasicBlock* allocBlock = llvm::BasicBlock::Create(*context, "vec.alloc", entryBlock->getParent());
    llvm::BasicBlock* copyBlock = llvm::BasicBlock::Create(*context, "vec.copy", entryBlock->getParent());
    llvm::BasicBlock* noCopyBlock = llvm::BasicBlock::Create(*context, "vec.no_copy", entryBlock->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(*context, "vec.merge", entryBlock->getParent());

    builder->CreateCondBr(needsRealloc, allocBlock, mergeBlock);

    // Alloc block - allocate or grow the array
    builder->SetInsertPoint(allocBlock);

    // New capacity: if 0, start with 4, else double it
    llvm::Value* newCap = builder->CreateSelect(
        needsAlloc,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 4),
        builder->CreateMul(currentCap, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 2)),
        "vec.new_cap"
    );

    // Calculate allocation size using actual element size
    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* allocSize = builder->CreateMul(newCap, elementSize, "vec.alloc_size");

    // Call malloc
    llvm::FunctionType* mallocType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::Type::getInt64Ty(*context)},
        false
    );
    llvm::Function* mallocFunc = module->getFunction("malloc");
    if (!mallocFunc) {
        mallocFunc = llvm::Function::Create(mallocType, llvm::Function::ExternalLinkage, "malloc", module.get());
    }
    llvm::Value* newDataPtr = builder->CreateCall(mallocFunc, {allocSize}, "vec.new_data");
    emitAllocTally(allocSize, node ? node->loc.line : 0, node ? node->loc.filePath : std::string());

    // If there was old data, copy it (using memcpy if size > 0)
    llvm::Value* hasData = builder->CreateICmpNE(currentSize, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), "vec.has_data");
    builder->CreateCondBr(hasData, copyBlock, noCopyBlock);

    // Copy block
    builder->SetInsertPoint(copyBlock);
    llvm::Value* copySize = builder->CreateMul(currentSize, elementSize, "vec.copy_size");
    llvm::FunctionType* memcpyType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::PointerType::get(*context, 0), llvm::PointerType::get(*context, 0), llvm::Type::getInt64Ty(*context)},
        false
    );
    llvm::Function* memcpyFunc = module->getFunction("memcpy");
    if (!memcpyFunc) {
        memcpyFunc = llvm::Function::Create(memcpyType, llvm::Function::ExternalLinkage, "memcpy", module.get());
    }
    builder->CreateCall(memcpyFunc, {newDataPtr, dataPtr, copySize});
    builder->CreateBr(noCopyBlock);

    // No copy block - update the Vec struct
    builder->SetInsertPoint(noCopyBlock);
    builder->CreateStore(newDataPtr, dataFieldPtr);
    builder->CreateStore(newCap, capFieldPtr);
    // Free the OLD data buffer that this growth step replaced. For String
    // elements the owned references were moved (memcpy'd, not released) into the
    // new buffer, so only the now-orphaned raw buffer is freed here — the Vec
    // keeps owning exactly the same set of elements in its new storage.
    llvm::Function* freeFunc = getOrCreateFreeFunction();
    builder->CreateCall(freeFunc, {dataPtr});
    builder->CreateBr(mergeBlock);

    // Merge block - both paths (alloc and no-alloc) meet here
    // IMPORTANT: This must be created last so it becomes func->back() and gets automatic terminator
    builder->SetInsertPoint(mergeBlock);

    // Reload data pointer (might have changed in alloc block)
    llvm::Value* finalDataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.final_data");

    // Reload size (shouldn't have changed, but for clarity)
    llvm::Value* reloadedSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.reloaded_size");

    // Calculate offset for new element using actual element size
    llvm::Value* elementSize2 = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* offset = builder->CreateMul(reloadedSize, elementSize2, "vec.offset");
    llvm::Value* elementPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), finalDataPtr, offset, "vec.element_ptr");

    // Store the value - need to handle different types
    if (elementType->isStructTy()) {
        // For structs, do a memcpy from the source to destination
        // valueToAdd should be a pointer to the struct
        llvm::Value* srcPtr = valueToAdd;
        if (!valueToAdd->getType()->isPointerTy()) {
            // If valueToAdd is a struct value (not a pointer), we need to create a temporary
            llvm::Value* tempAlloca = builder->CreateAlloca(elementType, nullptr, "vec.temp_struct");
            builder->CreateStore(valueToAdd, tempAlloca);
            srcPtr = tempAlloca;
        }

        llvm::FunctionType* memcpyType2 = llvm::FunctionType::get(
            llvm::PointerType::get(*context, 0),
            {llvm::PointerType::get(*context, 0), llvm::PointerType::get(*context, 0), llvm::Type::getInt64Ty(*context)},
            false
        );
        llvm::Function* memcpyFunc2 = module->getFunction("memcpy");
        if (!memcpyFunc2) {
            memcpyFunc2 = llvm::Function::Create(memcpyType2, llvm::Function::ExternalLinkage, "memcpy", module.get());
        }

        // A struct element that owns heap data (a Vec/String/my field) must be
        // deep-copied into the slot, not memcpy'd. A shallow copy makes the arena
        // element and the source binding share one inner buffer, so when both are
        // reclaimed on scope exit the same buffer is freed twice ("free(): double
        // free detected"). generateStructDeepCopy clones each owned field so the
        // slot owns data fully independent of the pushed value.
        bool structNeedsDeepCopy =
            elementType->isStructTy() &&
            typeOfNode(node->arguments[0]) &&
            isKnownStructTypeNode(typeOfNode(node->arguments[0]).get()) &&
            structTypeHasOwnedFields(typeOfNode(node->arguments[0]).get());

        // #284: an element that is itself a Vec owns heap data the same way a
        // struct with owned fields does -- and it is not a *named* struct, so the
        // isKnownStructTypeNode() test below never fired for it and the element was
        // memcpy'd shallow. Clone the inner payload so the outer slot owns it.
        // #373: a bare buffer copy is not enough -- the inner Vec's own elements
        // may be owned Strings/structs, and the source binding is released at the
        // end of its scope, so the copy must retain them too. generateVecDeepCopy
        // handles both levels (and recurses for deeper nesting).
        llvm::Type* nestedInnerTy = nullptr;
        const vyb::ast::TypeNode* nestedInnerAst = nullptr;
        if (!node->arguments.empty()) {
            // Use the ARGUMENT's type node: for `outer.push(inner)` that is the
            // inner Vec's own VecType, whereas the receiver's element child can be a
            // TypeName for nested generics and would never cast to VecType.
            if (auto argTy = typeOfNode(node->arguments[0].get())) {
                nestedInnerAst = vecElementTypeNode(argTy.get());
                if (nestedInnerAst) {
                    nestedInnerTy = codegenType(const_cast<vyb::ast::TypeNode*>(nestedInnerAst));
                }
            }
        }
        if (nestedInnerTy && nestedInnerAst && valueToAdd->getType() == elementType) {
            llvm::Value* srcStruct = builder->CreateLoad(elementType, srcPtr, "vec.push.nested_load");
            llvm::Value* cloned = generateVecDeepCopy(srcStruct, nestedInnerTy,
                                                     llvm::cast<llvm::StructType>(elementType),
                                                     nestedInnerAst);
            builder->CreateStore(cloned, elementPtr);
        } else if (nestedInnerTy && valueToAdd->getType() == elementType) {
            llvm::DataLayout dl(module.get());
            llvm::Value* srcStruct = builder->CreateLoad(elementType, srcPtr, "vec.push.nested_load");
            llvm::Value* cloned = deepCopyVecElement(srcStruct, elementType,
                                                     dl.getTypeAllocSize(nestedInnerTy));
            builder->CreateStore(cloned, elementPtr);
        } else if (structNeedsDeepCopy) {
            // Generate the deep copy of the source struct value.
            llvm::Value* deepCopy = generateStructDeepCopy(
                builder->CreateLoad(elementType, srcPtr, "vec.push.struct_load"),
                typeOfNode(node->arguments[0]).get(),
                llvm::cast<llvm::StructType>(elementType));
            builder->CreateStore(deepCopy, elementPtr);
        } else {
            builder->CreateCall(memcpyFunc2, {elementPtr, srcPtr, elementSize2});
        }
    } else {
        // For primitives, direct store
        builder->CreateStore(valueToAdd, elementPtr);
    }
    // A fresh owned-struct TEMP argument (e.g. `v.push(make_node(3))`) was deep-
    // copied into the slot above, so its ORIGINAL owned buffers are now dead and
    // must be reclaimed or they leak (#192). A named/borrow arg owns its own
    // cleanup and is intentionally left alone.
    reclaimFreshStructArgTemp(node, 0, valueToAdd, elementType);

    // Increment size
    llvm::Value* newSize = builder->CreateAdd(reloadedSize, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1), "vec.new_size");
    builder->CreateStore(newSize, sizeFieldPtr);
    VYB_CDBG << "DEBUG: Vec::push() called - element stored, returning Vec for chaining" << std::endl;

    // Return the Vec pointer to enable method chaining
    m_currentLLVMValue = vecPtr;
}

void LLVMCodegen::reclaimFreshStructArgTemp(vyb::ast::CallExpression* node, unsigned argIdx,
                                            llvm::Value* value, llvm::Type* elementType) {
    if (!node || argIdx >= node->arguments.size() || !value || !elementType) return;
    // Only a fresh owned-struct TEMP (a call or object literal created at this
    // site) is reclaimed here; a named/borrowed source is owned by its own
    // cleanup and must NOT be touched (mirrors pendingStructTempReclaims).
    bool fresh = dynamic_cast<ast::CallExpression*>(node->arguments[argIdx].get()) != nullptr ||
                 dynamic_cast<ast::ObjectLiteral*>(node->arguments[argIdx].get()) != nullptr;
    if (!fresh || !typeOfNode(node->arguments[argIdx])) return;
    const vyb::ast::TypeNode* at = typeOfNode(node->arguments[argIdx]).get();
    // A fresh Vec temp as the element (`rows.push(v2(a, b))` into a
    // `Vec<Vec<String>>`, `rows.set(0, v2(a, b))`): the slot above already
    // deep-copied the elements, so the temp's own buffer is unreachable and must be
    // released -- every nesting level included (reclaimVecStorage drops the element
    // String references and the inner Vec buffers, then frees the temp's storage).
    // A named source stays with its own cleanup: the freshness test above is what
    // keeps that from double-freeing.
    if (isVecTypeNode(at)) {
        // Only when the element type is known: the clone of a Vec with an unknown
        // element AST is a raw slot memcpy that shares the temp's inner buffers, so
        // freeing the temp under it would dangle. With the element known,
        // generateVecDeepCopy clones every nesting level independently.
        if (vecElementTypeNode(at) == nullptr) return;
        reclaimVecStorage(value, elementType, at, "vecarg.tmp");
        return;
    }
    if (!isKnownStructTypeNode(at) || !structTypeHasOwnedFields(at)) return;
    auto* st = llvm::dyn_cast<llvm::StructType>(elementType);
    if (!st) return;
    llvm::Value* src = value;
    if (!value->getType()->isPointerTy()) {
        llvm::Value* tA = builder->CreateAlloca(st, nullptr, "vecarg.tmp");
        builder->CreateStore(value, tA);
        src = tA;
    }
    std::set<std::string> visited;
    reclaimStructOwnedFieldsAt(src, at, st, visited);
}

void LLVMCodegen::handleVecPop(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::pop expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");

    // Load current size
    llvm::Value* currentSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.current_size");

    // Check if size > 0
    llvm::Value* isEmpty = builder->CreateICmpEQ(currentSize,
                                                llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0),
                                                "vec.is_empty");

    // For now, just decrement size if not empty
    llvm::Value* newSize = builder->CreateSub(currentSize,
                                             llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1),
                                             "vec.new_size");

    // Use select to avoid underflow: newSize = isEmpty ? 0 : (currentSize - 1)
    llvm::Value* safeNewSize = builder->CreateSelect(isEmpty,
                                                    llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0),
                                                    newSize,
                                                    "vec.safe_new_size");

    // Store new size before returning the removed value.
    builder->CreateStore(safeNewSize, sizeFieldPtr);

    llvm::Type* elementType = nullptr;
    if (typeOfNode(node)) {
        elementType = codegenType(typeOfNode(node).get());
    }
    if (!elementType) {
        elementType = llvm::Type::getInt64Ty(*context);
    }

    llvm::DataLayout dataLayout(module.get());
    uint64_t elementSizeBytes = dataLayout.getTypeAllocSize(elementType);
    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);

    llvm::Function* function = builder->GetInsertBlock()->getParent();
    llvm::BasicBlock* valueBB = llvm::BasicBlock::Create(*context, "vec.pop_value", function);
    llvm::BasicBlock* emptyBB = llvm::BasicBlock::Create(*context, "vec.pop_empty", function);
    llvm::BasicBlock* mergeBB = llvm::BasicBlock::Create(*context, "vec.pop_merge", function);
    builder->CreateCondBr(isEmpty, emptyBB, valueBB);

    builder->SetInsertPoint(valueBB);
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");
    llvm::Value* offset = builder->CreateMul(safeNewSize, elementSize, "vec.pop_offset");
    llvm::Value* elementPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, offset, "vec.pop_ptr");
    llvm::Value* poppedValue = builder->CreateLoad(elementType, elementPtr, "vec.popped_value");
    builder->CreateBr(mergeBB);
    valueBB = builder->GetInsertBlock();

    builder->SetInsertPoint(emptyBB);
    llvm::Value* emptyValue = llvm::Constant::getNullValue(elementType);
    builder->CreateBr(mergeBB);
    emptyBB = builder->GetInsertBlock();

    builder->SetInsertPoint(mergeBB);
    llvm::PHINode* result = builder->CreatePHI(elementType, 2, "vec.pop_result");
    result->addIncoming(emptyValue, emptyBB);
    result->addIncoming(poppedValue, valueBB);

    VYB_CDBG << "DEBUG: Vec::pop() called - size decremented" << std::endl;

    m_currentLLVMValue = result;
}

void LLVMCodegen::handleVecLen(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::len expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get pointer to size field
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");

    // Load and return current size
    m_currentLLVMValue = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.len");

    VYB_CDBG << "DEBUG: Vec::len() called" << std::endl;
}

// #308: reduce an index operand to the value the bounds compare and the offset
// multiply need. Two things can be wrong with the operand as lowered:
//
//  1. It is a POINTER. `visit(Identifier)` returns the alloca itself (rather than
//     loading it) whenever m_isLHSOfAssignment is set. A chained receiver such as
//     `outer.get(k).len()` is the trigger: the OUTER call evaluates its receiver in
//     pointer mode (see the `savedLHS` blocks in cgen_expr.cpp) and the inner
//     `get(k)` -- including the evaluation of `k` -- happens inside that window.
//     The alloca's allocated type is the declared index type, so a single load
//     recovers the intended value.
//  2. It is an INTEGER of a different width than the receiver indexes by. Indexing
//     is i64 throughout, so a narrow index (e.g. a UInt8 loop counter) is widened.
//
// Anything else (a float, an aggregate) is a genuine type error and is reported
// rather than coerced: silently reinterpreting it would trade a loud failure for a
// wrong address.
llvm::Value* LLVMCodegen::coerceVecIndexToI64(llvm::Value* index) {
    llvm::Type* i64Type = llvm::Type::getInt64Ty(*context);
    if (index->getType() == i64Type) return index;
    if (index->getType()->isPointerTy()) {
        if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(index)) {
            return builder->CreateLoad(alloca->getAllocatedType(), index, "vec.index.load");
        }
        // A pointer that is not an alloca cannot be an index: loading it would read
        // whatever it points at, which is not the index value.
        return nullptr;
    }
    if (index->getType()->isIntegerTy()) {
        return builder->CreateIntCast(index, i64Type, /*isSigned=*/true, "vec.index.wide");
    }
    return nullptr;
}

void LLVMCodegen::handleVecGet(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::get expects exactly 1 argument (index)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the index argument
    node->arguments[0]->accept(*this);
    llvm::Value* index = m_currentLLVMValue;
    if (!index) {
        logError(node->loc, "Failed to evaluate index for Vec::get");
        return;
    }

    // Get the element type from the CallExpression's type (return type)
    // The semantic analyzer should have set this to the element type (T from Vec<T>)
    // #297: `get` on a `Vec<Vec<T>>` slot is typed `their<Vec<T>>` (semantic.cpp),
    // so the call yields the ADDRESS of the slot's { ptr, i64, i64 } header -- a
    // borrow -- and allocates nothing. Reads through the borrow (a chained `get`,
    // `len()`, or an aspect call) operate on the slot in place, and #260 already
    // rejects mutation through a `get` temporary. The stride is the header size,
    // read from the borrowed Vec's own type; the wrapper itself lowers to a bare
    // pointer and cannot supply it.
    vyb::ast::TypeNode* borrowedVec = borrowedVecInnerNode(typeOfNode(node).get());
    llvm::Type* elementLLVMType = nullptr;
    uint64_t elementSizeBytes = 8; // Default to 8 bytes

    if (borrowedVec) {
        elementLLVMType = codegenType(borrowedVec);
        if (elementLLVMType) {
            llvm::DataLayout dataLayout(module.get());
            elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);
        }
    } else if (typeOfNode(node)) {
        // Convert AST type to LLVM type
        elementLLVMType = codegenType(typeOfNode(node).get());
        if (elementLLVMType) {
            llvm::DataLayout dataLayout(module.get());
            elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);
        }
    }

    // Fallback to i64 if we couldn't determine the type
    if (!elementLLVMType) {
        elementLLVMType = llvm::Type::getInt64Ty(*context);
        elementSizeBytes = 8;
    }

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");

    // Load the data pointer and size
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");
    llvm::Value* size = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");

    // #308: normalize the index operand before it reaches the compare and the
    // offset multiply below. See coerceVecIndexToI64 for why a chained receiver
    // (`bufs.get(k).len()`) hands us the alloca (a `ptr`) rather than a loaded i64.
    index = coerceVecIndexToI64(index);
    if (!index) {
        logError(node->loc, "Vec::get index must be an integer");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Indexes are signed Int values at the language level. An unsigned compare
    // rejects both negative indexes (which become large unsigned values) and
    // indexes at or beyond the current size before calculating an address.
    llvm::Value* indexInBounds = builder->CreateICmpULT(index, size, "vec.get.in_bounds");
    llvm::BasicBlock* boundsCheckBlock = builder->GetInsertBlock();
    llvm::BasicBlock* validBlock = llvm::BasicBlock::Create(
        *context, "vec.get.valid", boundsCheckBlock->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(
        *context, "vec.get.merge", boundsCheckBlock->getParent());
    // #297: a borrow result keeps the existing default-element behaviour for an
    // out-of-bounds index by pointing at a zeroed header local, so no address past
    // the buffer is ever formed.
    llvm::Value* zeroHeaderSlot = nullptr;
    if (borrowedVec && elementLLVMType) {
        zeroHeaderSlot = builder->CreateAlloca(elementLLVMType, nullptr, "vec.get.zero_header");
        builder->CreateStore(llvm::ConstantAggregateZero::get(elementLLVMType), zeroHeaderSlot);
    }
    builder->CreateCondBr(indexInBounds, validBlock, mergeBlock);

    builder->SetInsertPoint(validBlock);

    // Calculate offset: data_ptr + (index * element_size)
    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* offset = builder->CreateMul(index, elementSize, "vec.offset");
    llvm::Value* elementPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, offset, "vec.element_ptr");

    // Load the element value based on type. The valid path rejoins the
    // out-of-bounds default below so no invalid address is ever dereferenced.
    llvm::Value* element;
    llvm::BasicBlock* validIncoming = validBlock;
    if (borrowedVec && elementLLVMType) {
        // #297: the borrow IS the slot address -- nothing is loaded and nothing is
        // allocated, so no temporary produced by this call can leak.
        element = elementPtr;
    } else if (elementLLVMType->isStructTy()) {
        element = builder->CreateLoad(elementLLVMType, elementPtr, "vec.element_struct");
        // A struct element that owns heap data is returned by shallow load, which
        // aliases the slot's inner buffers into the caller's fresh binding. When
        // that binding is reclaimed on scope exit it frees the same buffers the
        // slot (and any other get() caller) still owns -> double free. Deep-copy
        // owned fields so the returned value owns data independent of the slot.
        // #284/#297: a Vec element never reaches this branch -- `get` on a
        // `Vec<Vec<T>>` slot is typed as a borrow and returns the slot address above,
        // so there is no struct copy to deepen.
        std::string nodeTypeName = typeOfNode(node) ? typeOfNode(node)->toString() : std::string();
        if (typeOfNode(node) &&
            isKnownStructTypeNode(typeOfNode(node).get()) &&
            structTypeHasOwnedFields(typeOfNode(node).get())) {
            element = generateStructDeepCopy(
                element, typeOfNode(node).get(), llvm::cast<llvm::StructType>(elementLLVMType));
            // generateStructDeepCopy may emit new blocks (e.g. a Vec-field clone
            // loop). The deep-copied value is defined in that last block, so the
            // merge PHI must treat it (not the original validBlock) as the
            // incoming predecessor, or LLVM verification fails ("PHI node entries
            // do not match predecessors").
            validIncoming = builder->GetInsertBlock();
        }
        // #382: a String element is an LLVM struct too, but `isKnownStructTypeNode`
        // excludes String, so it never takes the deep copy above -- the load above is
        // a shallow copy of the slot, leaving the result aliasing the reference the
        // Vec holds on that element. A `get` hands a *value* to its caller, so the
        // caller must own a reference of its own: retain it, exactly as `push` and
        // `set` do for the elements they adopt. Without this the caller's reclaim
        // drops a reference it never took, and the temp-receiver reclaim at the call
        // site cannot run at all because the result would dangle.
        if (isVybStringStructType(elementLLVMType)) {
            emitStrSiteMarker(10);
            retainStringValue(element);
        }
        // #439 / #427 defects 6/7: a closure element and an `our`/`mild` element are
        // handed back as a value whose caller owns a reference (the binding path
        // treats a call result as already retained) -- same rule as the String
        // element above. `validIncoming` follows the retain's blocks so the merge
        // PHI below names the right predecessor.
        retainElementRef(element, elementLLVMType, typeOfNode(node).get(),
                         elementTypeIsMildHandle(vecElementNodeFromReceiver(node)),
                         &validIncoming);
    } else {
        element = builder->CreateLoad(elementLLVMType, elementPtr, "vec.element");
        // #427 defects 6/7: a `mild` element is a bare control-block pointer, not a
        // struct, so it takes THIS branch. Its caller owns the reference it receives
        // (the binding path treats an accessor result as a transferring source), so
        // take one here, exactly as the String and closure element paths above do.
        // `validIncoming` follows the retain's blocks so the merge PHI below names the
        // right predecessor. The AST comes from the RECEIVER's element type, not the
        // call's: `last`/`first` are typed as an optional, which would hide the ref.
        retainElementRef(element, elementLLVMType, vecElementNodeFromReceiver(node),
                         elementTypeIsMildHandle(vecElementNodeFromReceiver(node)),
                         &validIncoming);
    }
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    if (borrowedVec && elementLLVMType) {
        // #297: the result is the borrow -- the slot address, or the zeroed header
        // local for an out-of-bounds index.
        llvm::PHINode* borrowResult = builder->CreatePHI(
            llvm::PointerType::get(*context, 0), 2, "vec.get.borrow");
        borrowResult->addIncoming(element, validIncoming);
        borrowResult->addIncoming(zeroHeaderSlot, boundsCheckBlock);
        m_currentLLVMValue = borrowResult;

        VYB_CDBG << "DEBUG: Vec::get() yields a borrow of the element slot" << std::endl;
        return;
    }
    llvm::Value* defaultValue;
    if (elementLLVMType->isIntegerTy()) {
        defaultValue = llvm::ConstantInt::get(elementLLVMType, 0);
    } else if (elementLLVMType->isFloatingPointTy()) {
        defaultValue = llvm::ConstantFP::get(elementLLVMType, 0.0);
    } else if (elementLLVMType->isStructTy() || elementLLVMType->isArrayTy()) {
        defaultValue = llvm::ConstantAggregateZero::get(elementLLVMType);
    } else {
        defaultValue = llvm::Constant::getNullValue(elementLLVMType);
    }
    llvm::PHINode* result = builder->CreatePHI(elementLLVMType, 2, "vec.get.result");
    result->addIncoming(element, validIncoming);
    result->addIncoming(defaultValue, boundsCheckBlock);
    m_currentLLVMValue = result;

    VYB_CDBG << "DEBUG: Vec::get() called - bounds-safe element retrieval" << std::endl;
}

void LLVMCodegen::handleVecLast(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::last expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Element type from the CallExpression's return type (semantic analyzer sets
    // this to T from Vec<T>), mirroring Vec::get.
    llvm::Type* elementLLVMType = nullptr;
    uint64_t elementSizeBytes = 8;
    if (typeOfNode(node)) {
        elementLLVMType = codegenType(typeOfNode(node).get());
        if (elementLLVMType) {
            llvm::DataLayout dataLayout(module.get());
            elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);
        }
    }
    if (!elementLLVMType) {
        elementLLVMType = llvm::Type::getInt64Ty(*context);
        elementSizeBytes = 8;
    }

    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");
    llvm::Value* size = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");

    // last index = size - 1. For an empty Vec, size-1 underflows to a huge
    // unsigned value, so the same unsigned bound check as get() rejects it and
    // the empty Vec yields the type's default (never dereferencing garbage).
    llvm::Value* lastIndex = builder->CreateSub(
        size, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1), "vec.last_index");
    llvm::Value* indexInBounds = builder->CreateICmpULT(lastIndex, size, "vec.last.in_bounds");
    llvm::BasicBlock* boundsCheckBlock = builder->GetInsertBlock();
    llvm::BasicBlock* validBlock = llvm::BasicBlock::Create(
        *context, "vec.last.valid", boundsCheckBlock->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(
        *context, "vec.last.merge", boundsCheckBlock->getParent());
    builder->CreateCondBr(indexInBounds, validBlock, mergeBlock);

    builder->SetInsertPoint(validBlock);
    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* offset = builder->CreateMul(lastIndex, elementSize, "vec.last.offset");
    llvm::Value* elementPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, offset, "vec.last.element_ptr");

    llvm::Value* element;
    llvm::BasicBlock* validIncoming = validBlock;
    if (elementLLVMType->isStructTy()) {
        element = builder->CreateLoad(elementLLVMType, elementPtr, "vec.last.element_struct");
        // Deep-copy owned struct fields so the returned value owns data
        // independent of the Vec slot (avoids double free on slot/caller reclaim).
        if (typeOfNode(node) &&
            isKnownStructTypeNode(typeOfNode(node).get()) &&
            structTypeHasOwnedFields(typeOfNode(node).get())) {
            element = generateStructDeepCopy(
                element, typeOfNode(node).get(), llvm::cast<llvm::StructType>(elementLLVMType));
            validIncoming = builder->GetInsertBlock();
        }
        // #382: a String element is excluded from the deep copy above (see
        // `isKnownStructTypeNode`), so the load is a shallow copy of the slot and the
        // result aliases the reference the Vec holds. `first`/`last`/`peek` hand a
        // value back, so the caller takes its own reference -- same rule as `get`.
        if (isVybStringStructType(elementLLVMType)) {
            emitStrSiteMarker(11);
            retainStringValue(element);
        }
        // #439 / #427 defects 6/7: a closure element and an `our`/`mild` element are
        // handed back as a value whose caller owns a reference (the binding path
        // treats a call result as already retained) -- same rule as `get`.
        retainElementRef(element, elementLLVMType, typeOfNode(node).get(),
                         elementTypeIsMildHandle(vecElementNodeFromReceiver(node)),
                         &validIncoming);
    } else {
        element = builder->CreateLoad(elementLLVMType, elementPtr, "vec.last.element");
        // #427 defects 6/7: same as `get` -- a `mild` element is a pointer, so the
        // caller of `last` owns the reference it receives. The AST is the receiver's
        // element type (`last` itself is typed as an optional).
        retainElementRef(element, elementLLVMType, vecElementNodeFromReceiver(node),
                         elementTypeIsMildHandle(vecElementNodeFromReceiver(node)),
                         &validIncoming);
    }
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    llvm::Value* defaultValue;
    if (elementLLVMType->isIntegerTy()) {
        defaultValue = llvm::ConstantInt::get(elementLLVMType, 0);
    } else if (elementLLVMType->isFloatingPointTy()) {
        defaultValue = llvm::ConstantFP::get(elementLLVMType, 0.0);
    } else if (elementLLVMType->isStructTy() || elementLLVMType->isArrayTy()) {
        defaultValue = llvm::ConstantAggregateZero::get(elementLLVMType);
    } else {
        defaultValue = llvm::Constant::getNullValue(elementLLVMType);
    }
    llvm::PHINode* result = builder->CreatePHI(elementLLVMType, 2, "vec.last.result");
    result->addIncoming(element, validIncoming);
    result->addIncoming(defaultValue, boundsCheckBlock);
    m_currentLLVMValue = result;

    VYB_CDBG << "DEBUG: Vec::last() called - bounds-safe tail element retrieval" << std::endl;
}

void LLVMCodegen::handleVecSet(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 2) {
        logError(node->loc, "Vec::set expects exactly 2 arguments (index, value)");
        m_currentLLVMValue = nullptr;
        return;
    }

    node->arguments[0]->accept(*this);
    llvm::Value* index = m_currentLLVMValue;
    node->arguments[1]->accept(*this);
    llvm::Value* value = m_currentLLVMValue;
    if (!index || !value) {
        logError(node->loc, "Failed to evaluate index/value for Vec::set");
        m_currentLLVMValue = nullptr;
        return;
    }

    // #308: same index normalization as Vec::get -- a chained receiver leaves the
    // index as a `ptr` here too, which would fail the bounds compare below.
    index = coerceVecIndexToI64(index);
    if (!index) {
        logError(node->loc, "Vec::set index must be an integer");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Same single-layout normalization as push: a raw char* String element must
    // live in the Vec as the canonical { ptr, i64 } struct -- but an
    // `our<T>`/`mild<T>` element is itself a bare pointer (#427 defects 6/7), so it
    // must not be wrapped into that struct.
    llvm::Type* elementLLVMType = vecElementTypeFromReceiver(node);
    const vyb::ast::TypeNode* setAst = vecElementNodeFromReceiver(node);
    if (!setAst) setAst = typeOfNode(node->arguments[1]).get();
    if (!elementTypeIsMildHandle(setAst) && !elementTypeIsOwnedHandle(setAst)) {
        value = normalizeVecStringElement(value);
    }

    // Determine the element type from the Vec's declared element type (#281); the
    // value's own type is only a fallback, or a `Vec<UInt8>` would stride by 8.
    if (!elementLLVMType) elementLLVMType = value->getType();
    if (!elementLLVMType) elementLLVMType = llvm::Type::getInt64Ty(*context);
    uint64_t elementSizeBytes = 8;
    {
        llvm::DataLayout dataLayout(module.get());
        elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);
    }
    if (value->getType() != elementLLVMType &&
        elementLLVMType->isIntegerTy() && value->getType()->isIntegerTy()) {
        value = builder->CreateIntCast(value, elementLLVMType, /*isSigned=*/false,
                                       "vec.set.coerce");
    }

    llvm::Value* dataPtr = builder->CreateLoad(
        llvm::PointerType::get(*context, 0),
        builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.set.data_ptr"),
        "vec.set.data");

    llvm::Value* size = builder->CreateLoad(
        llvm::Type::getInt64Ty(*context),
        builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.set.size_ptr"),
        "vec.set.size");
    llvm::Value* indexInBounds = builder->CreateICmpULT(index, size, "vec.set.in_bounds");
    llvm::BasicBlock* boundsCheckBlock = builder->GetInsertBlock();
    llvm::BasicBlock* validBlock = llvm::BasicBlock::Create(
        *context, "vec.set.valid", boundsCheckBlock->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(
        *context, "vec.set.merge", boundsCheckBlock->getParent());
    builder->CreateCondBr(indexInBounds, validBlock, mergeBlock);

    builder->SetInsertPoint(validBlock);

    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* offset = builder->CreateMul(index, elementSize, "vec.set.offset");
    llvm::Value* elementPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, offset, "vec.set.element_ptr");

    // String elements: the overwritten slot's reference is dropped and the new
    // value is stored with its own reference (a fresh transfer already owns one;
    // a borrowed source must be retained).
    // #284: a Vec element stored into another Vec must own its own buffer.
    // Without this, `outer.set(i, inner)` aliased the source binding's buffer --
    // the slot dangled once the source scope closed (silent garbage) and could be
    // freed twice. Release the overwritten slot's buffer, then store a clone.
    llvm::Type* nestedInnerTy = nullptr;
    const vyb::ast::TypeNode* nestedInnerAst = nullptr;
    if (node->arguments.size() >= 2) {
        // Same as push: the ARGUMENT's node is the inner Vec's VecType (#284).
        if (auto argTy = typeOfNode(node->arguments[1].get())) {
            nestedInnerAst = vecElementTypeNode(argTy.get());
            if (nestedInnerAst) {
                nestedInnerTy = codegenType(const_cast<vyb::ast::TypeNode*>(nestedInnerAst));
            }
        }
    }
    if (nestedInnerTy && nestedInnerAst && value->getType() == elementLLVMType) {
        llvm::Value* oldElem = builder->CreateLoad(elementLLVMType, elementPtr,
                                                  "vec.set.old_nested");
        llvm::Value* oldData = builder->CreateExtractValue(oldElem, 0,
                                                          "vec.set.old_nested_data");
        llvm::Value* oldLen = builder->CreateExtractValue(oldElem, 1,
                                                         "vec.set.old_nested_len");
        // Drop the overwritten slot's own references before freeing its buffer: the
        // slot owns one reference per element it holds (#373). Only a Vec<String>
        // inner buffer holds string references; deeper nesting keeps them shared
        // (a leak, never a double free).
        bool nestedInnerIsString = false;
        if (node->arguments.size() >= 2) {
            if (auto argTy = typeOfNode(node->arguments[1].get())) {
                nestedInnerIsString = isVecOfStringTypeNode(argTy.get());
            }
        }
        if (nestedInnerIsString) {
            builder->CreateCall(getOrCreateVybStringReleaseEachFunction(), {oldData, oldLen});
        }
        builder->CreateCall(getOrCreateFreeFunction(), {oldData});
        // Clone the inner Vec *with* its elements' owned references, so the slot
        // stays valid after the source binding is released.
        llvm::Value* setSrcVecValue = value;
        value = generateVecDeepCopy(value, nestedInnerTy,
                                    llvm::cast<llvm::StructType>(elementLLVMType),
                                    nestedInnerAst);
        // A fresh Vec TEMP as the assigned value (`rows.set(i, build_row(a, b))`) was
        // cloned just above with its elements' own references, so the temp's own
        // storage is unreachable and gets reclaimed (every nesting level). A named
        // source owns its own cleanup -- the freshness test inside the helper keeps
        // that from double-freeing.
        reclaimFreshStructArgTemp(node, 1, setSrcVecValue, elementLLVMType);
    } else if (nestedInnerTy && value->getType() == elementLLVMType) {
        llvm::DataLayout dl(module.get());
        llvm::Value* oldElem = builder->CreateLoad(elementLLVMType, elementPtr,
                                                  "vec.set.old_nested");
        llvm::Value* oldData = builder->CreateExtractValue(oldElem, 0,
                                                          "vec.set.old_nested_data");
        builder->CreateCall(getOrCreateFreeFunction(), {oldData});
        value = deepCopyVecElement(value, elementLLVMType, dl.getTypeAllocSize(nestedInnerTy));
    } else if (elementLLVMType && isVybStringStructType(elementLLVMType)) {
        llvm::Value* oldElem = builder->CreateLoad(elementLLVMType, elementPtr, "vec.set.old_elem");
        releaseStringValue(oldElem);
        if (!exprIsStringTransfer(node->arguments[1].get())) {
            emitStrSiteMarker(12);
            retainStringValue(value);
        }
    } else if (isClosureElementType(elementLLVMType, typeOfNode(node->arguments[1]).get()) ||
               elementTypeIsMildHandle(vecElementNodeFromReceiver(node))) {
        // #439 / #427 defects 6/7: the slot owns one reference -- drop the
        // overwritten slot's reference and take one for the incoming value (a fresh
        // literal or handle starts at count 0/1, a binding keeps its own reference
        // too), so the Vec's reclaim releases exactly one per slot.
        // The ownership decision keys on the SLOT's element type (see push): inside a
        // monomorphized generic body the incoming expression may still be typed `T`.
        const vyb::ast::TypeNode* incomingAst = vecElementNodeFromReceiver(node);
        if (!incomingAst) incomingAst = typeOfNode(node->arguments[1]).get();
        const bool setSlotIsWeakHandle = elementTypeIsMildHandle(incomingAst);
        llvm::Value* oldElem = builder->CreateLoad(elementLLVMType, elementPtr, "vec.set.old_elem");
        releaseElementValue(oldElem, elementLLVMType, incomingAst, setSlotIsWeakHandle,
                            "vec.set.old");
        retainElementRef(value, elementLLVMType, incomingAst, setSlotIsWeakHandle, nullptr);
        // Same fresh-temp release as push: the slot owns its own weak count now, so a
        // fresh `soft(...)` source must drop the reference it was created with.
        if (freshOwningCallArgKind(node->arguments[1].get()) == 2 ||
            argIsWeakHandleAccessorTemp(node->arguments[1].get())) {
            releaseMildControlBlock(value, "vec.set.temparg.mild");
        }
        // #427/#451: the owned-handle twin of the rule above (see vec.push).
        if (freshOwningCallArgKind(node->arguments[1].get()) == 1 &&
            elementTypeIsOwnedHandle(incomingAst)) {
            releaseOurControlBlock(value, "vec.set.temparg.our", incomingAst, elementLLVMType);
        }
    } else if (elementLLVMType && elementLLVMType->isStructTy() &&
               typeOfNode(node->arguments[1]) &&
               isKnownStructTypeNode(typeOfNode(node->arguments[1]).get()) &&
               structTypeHasOwnedFields(typeOfNode(node->arguments[1]).get())) {
        // Struct element owning heap data: release the overwritten slot's owned
        // fields (it is being dropped), then store a deep copy of the new value
        // so the slot owns data independent of the assigning source (shallow copy
        // would alias and double-free on scope exit).
        std::set<std::string> visited;
        reclaimStructOwnedFieldsAt(
            elementPtr, typeOfNode(node->arguments[1]).get(),
            llvm::cast<llvm::StructType>(elementLLVMType), visited);
        llvm::Value* deepCopy = generateStructDeepCopy(
            value, typeOfNode(node->arguments[1]).get(),
            llvm::cast<llvm::StructType>(elementLLVMType));
        // A fresh owned-struct TEMP new-value (e.g. `v.set(i, make_node(5))`)
        // was deep-copied above; reclaim its original buffers (#192). A named
        // source owns its own cleanup and is intentionally left alone.
        reclaimFreshStructArgTemp(node, 1, value, elementLLVMType);
        value = deepCopy;
    }

    builder->CreateStore(value, elementPtr);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::handleVecPushArray(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::push_array expects exactly 1 argument (array)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the array argument
    node->arguments[0]->accept(*this);
    llvm::Value* arrayValue = m_currentLLVMValue;
    if (!arrayValue) {
        logError(node->loc, "Failed to evaluate array argument for Vec::push_array");
        return;
    }

    VYB_CDBG << "DEBUG: Vec::push_array() called - pushing entire array" << std::endl;

    // For now, placeholder implementation - would need proper array iteration
    // Return the Vec reference for method chaining
    m_currentLLVMValue = vecPtr;
}

llvm::Value* LLVMCodegen::normalizeVecStringElement(llvm::Value* value) {
    if (!value) return value;
    // A raw `char*` String value (from __vyb_string_concat, __vyb_int_to_string,
    // and friends) is wrapped into the canonical anonymous { ptr, i64 } String
    // struct on store. Everything else (already-struct Strings, Ints, owned
    // struct pointers, ...) is left untouched.
    if (value->getType() != int8PtrType) return value;

    llvm::StructType* strTy = llvm::StructType::get(*context,
        {int8PtrType, llvm::Type::getInt64Ty(*context)}, /*isPacked=*/false);
    llvm::Function* strlenF = module->getFunction("strlen");
    if (!strlenF) {
        llvm::FunctionType* ft = llvm::FunctionType::get(
            llvm::Type::getInt64Ty(*context), {int8PtrType}, false);
        strlenF = llvm::Function::Create(ft, llvm::Function::ExternalLinkage,
                                         "strlen", module.get());
    }
    llvm::Value* len = builder->CreateCall(strlenF, {value}, "vec.str.len");
    llvm::Value* v = llvm::UndefValue::get(strTy);
    v = builder->CreateInsertValue(v, value, 0, "vec.str.ptr");
    v = builder->CreateInsertValue(v, len, 1, "vec.str.struct");
    return v;
}

void LLVMCodegen::handleVecToArray(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::to_array expects exactly 1 argument (array size)");
        m_currentLLVMValue = nullptr;
        return;
    }

    VYB_CDBG << "DEBUG: Vec::to_array() called - converting to fixed array" << std::endl;

    // The call's static type is the fixed array target, e.g. `[T; N]`. Recover
    // the element type from that annotation; the length N is the (compile-time)
    // size argument. Together they give a real `[N x T]` value instead of the
    // old placeholder scalar.
    llvm::ArrayType* arrayTy = nullptr;
    ast::TypeNode* resultType = typeOfNode(node).get();
    if (ast::ArrayType* arrAst = dynamic_cast<ast::ArrayType*>(resultType)) {
        llvm::Type* elemTy = arrAst->elementType ? codegenType(arrAst->elementType.get()) : nullptr;
        if (elemTy) {
            llvm::Value* sizeV = nullptr;
            if (ast::IntegerLiteral* sz = dynamic_cast<ast::IntegerLiteral*>(node->arguments[0].get())) {
                uint64_t n = sz->isUnsigned ? (uint64_t)sz->uvalue : (uint64_t)sz->value;
                sizeV = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), n);
            } else {
                node->arguments[0]->accept(*this);
                sizeV = m_currentLLVMValue;
            }
            if (sizeV) {
                if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(sizeV)) {
                    uint64_t n = ci->getZExtValue();
                    if (n > 0) arrayTy = llvm::ArrayType::get(elemTy, n);
                } else {
                    arrayTy = nullptr; // runtime-sized targets need more work
                }
            }
        }
    }

    if (!arrayTy) {
        logError(node->loc, "Vec::to_array requires a fixed-size array target (e.g. `[Int; 2]`)");
        m_currentLLVMValue = nullptr;
        return;
    }

    llvm::Type* elemTy = arrayTy->getElementType();
    const uint64_t count = arrayTy->getNumElements();
    llvm::DataLayout dl(module.get());
    const uint64_t elemBytes = dl.getTypeAllocSize(elemTy);

    // Dense storage: { ptr data, i64 size, i64 capacity }. Fetch the data pointer
    // and the Vec's logical size so we copy only up to what is actually present.
    llvm::Value* dataPtr = builder->CreateLoad(
        llvm::PointerType::get(*context, 0),
        builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.toarr.data_ptr"),
        "vec.toarr.data");
    llvm::Value* vecSize = builder->CreateLoad(
        llvm::Type::getInt64Ty(*context),
        builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.toarr.size_ptr"),
        "vec.toarr.size");

    llvm::Value* result = llvm::UndefValue::get(arrayTy);
    for (unsigned i = 0; i < count; ++i) {
        llvm::Value* idx = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), i);
        llvm::Value* offset = builder->CreateMul(
            idx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elemBytes), "vec.toarr.off");
        llvm::Value* elemPtr = builder->CreateGEP(
            llvm::Type::getInt8Ty(*context), dataPtr, offset, "vec.toarr.elem");
        llvm::Value* loaded = builder->CreateLoad(elemTy, elemPtr, "vec.toarr.val");
        result = builder->CreateInsertValue(result, loaded, {i}, "vec.toarr.arr");
    }
    m_currentLLVMValue = result;
}

void LLVMCodegen::handleVecClear(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::clear expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // If the Vec holds String elements, each element's reference must be dropped
    // before the storage is logically emptied, or the buffers would leak.
    llvm::Type* elemType = nullptr;
    if (typeOfNode(node)) {
        elemType = codegenType(typeOfNode(node).get());
    }
    if (elemType && isVybStringStructType(elemType)) {
        llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.clear.data_ptr");
        llvm::Value* sizeFieldPtrC = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.clear.size_ptr");
        llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.clear.data");
        llvm::Value* curSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtrC, "vec.clear.size");
        releaseStringElements(dataPtr, curSize);
    }

    // Get pointer to size field and set to 0
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    builder->CreateStore(llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), sizeFieldPtr);

    VYB_CDBG << "DEBUG: Vec::clear() called - size reset to 0" << std::endl;

    // Return void
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::handleVecIsEmpty(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::is_empty expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get pointer to size field
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* currentSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.current_size");

    // Check if size == 0
    llvm::Value* isEmpty = builder->CreateICmpEQ(currentSize,
                                                llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0),
                                                "vec.is_empty");

    VYB_CDBG << "DEBUG: Vec::is_empty() called" << std::endl;

    // Return boolean result
    m_currentLLVMValue = isEmpty;
}

void LLVMCodegen::handleVecCapacity(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 0) {
        logError(node->loc, "Vec::capacity expects no arguments");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get pointer to capacity field
    llvm::Value* capacityFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 2, "vec.capacity_ptr");

    // Load and return current capacity
    m_currentLLVMValue = builder->CreateLoad(llvm::Type::getInt64Ty(*context), capacityFieldPtr, "vec.capacity");

    VYB_CDBG << "DEBUG: Vec::capacity() called" << std::endl;
}

void LLVMCodegen::handleVecConcat(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::concat expects exactly 1 argument (other Vec)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the other Vec argument
    node->arguments[0]->accept(*this);
    llvm::Value* otherVec = m_currentLLVMValue;
    if (!otherVec) {
        logError(node->loc, "Failed to evaluate Vec argument for Vec::concat");
        return;
    }

    VYB_CDBG << "DEBUG: Vec::concat() called - concatenating with another Vec" << std::endl;

    // The other Vec argument arrives as a struct value (e.g. loaded from a
    // variable); back it with a temporary alloca so both buffers can be read
    // through the { data, size, capacity } field GEPs below.
    if (!otherVec->getType()->isPointerTy()) {
        llvm::Value* tempAlloca = builder->CreateAlloca(otherVec->getType(), nullptr, "vec.concat.other");
        builder->CreateStore(otherVec, tempAlloca);
        otherVec = tempAlloca;
    }

    // Resolve the element type (and byte size) from the Vec<T> result type so
    // the combined buffer is laid out exactly like the source vectors.
    llvm::Type* elementLLVMType = nullptr;
    vyb::ast::TypeNode* elemNode = nullptr;
    if (auto* vt = dynamic_cast<ast::VecType*>(typeOfNode(node).get())) {
        elemNode = vt->elementType.get();
    } else if (auto* tn = dynamic_cast<ast::TypeName*>(typeOfNode(node).get())) {
        if (!tn->genericArgs.empty()) elemNode = tn->genericArgs[0].get();
    }
    if (elemNode) elementLLVMType = codegenType(elemNode);
    if (!elementLLVMType) elementLLVMType = llvm::Type::getInt64Ty(*context); // fallback
    llvm::DataLayout dataLayout(module.get());
    const uint64_t elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);

    // Load this Vec's data pointer and size.
    llvm::Value* thisDataPtr = builder->CreateLoad(
        llvm::PointerType::get(*context, 0),
        builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.concat.data_ptr"),
        "vec.concat.data");
    llvm::Value* thisSize = builder->CreateLoad(
        llvm::Type::getInt64Ty(*context),
        builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.concat.size_ptr"),
        "vec.concat.size");

    // Load the other Vec's data pointer and size.
    llvm::Value* otherDataPtr = builder->CreateLoad(
        llvm::PointerType::get(*context, 0),
        builder->CreateStructGEP(vecStructType, otherVec, 0, "vec.concat.other_data_ptr"),
        "vec.concat.other_data");
    llvm::Value* otherSize = builder->CreateLoad(
        llvm::Type::getInt64Ty(*context),
        builder->CreateStructGEP(vecStructType, otherVec, 1, "vec.concat.other_size_ptr"),
        "vec.concat.other_size");

    // A fresh combined vector sized exactly to hold both element ranges.
    llvm::Value* zero = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0);
    llvm::Value* elemSizeVal = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* newCap = builder->CreateAdd(thisSize, otherSize, "vec.concat.cap");
    llvm::Value* allocBytes = builder->CreateMul(newCap, elemSizeVal, "vec.concat.bytes");

    llvm::Function* currentFunc = builder->GetInsertBlock()->getParent();
    llvm::Function* mallocFunc = getOrCreateMallocFunction();
    llvm::Value* newDataPtr = builder->CreateCall(mallocFunc, {allocBytes}, "vec.concat.new_data");

    // Guarded memcpy so an empty side never reads from an uninitialized buffer.
    llvm::Value* hasThis = builder->CreateICmpSGT(thisSize, zero, "vec.concat.has_this");
    llvm::Value* hasOther = builder->CreateICmpSGT(otherSize, zero, "vec.concat.has_other");
    llvm::Value* hasData = builder->CreateOr(hasThis, hasOther, "vec.concat.has_data");

    llvm::BasicBlock* copyBB = llvm::BasicBlock::Create(*context, "vec.concat.copy", currentFunc);
    llvm::BasicBlock* copyThisBB = llvm::BasicBlock::Create(*context, "vec.concat.copy_this", currentFunc);
    llvm::BasicBlock* copyOtherBB = llvm::BasicBlock::Create(*context, "vec.concat.copy_other", currentFunc);
    llvm::BasicBlock* doneBB = llvm::BasicBlock::Create(*context, "vec.concat.done", currentFunc);
    builder->CreateCondBr(hasData, copyBB, doneBB);

    builder->SetInsertPoint(copyBB);
    llvm::Function* memcpyFunc = getOrCreateMemcpyFunction();
    llvm::Value* thisBytes = builder->CreateMul(thisSize, elemSizeVal, "vec.concat.this_bytes");
    llvm::Value* otherBytes = builder->CreateMul(otherSize, elemSizeVal, "vec.concat.other_bytes");
    builder->CreateCondBr(hasThis, copyThisBB, copyOtherBB);

    builder->SetInsertPoint(copyThisBB);
    builder->CreateCall(memcpyFunc, {newDataPtr, thisDataPtr, thisBytes});
    builder->CreateBr(copyOtherBB);

    builder->SetInsertPoint(copyOtherBB);
    llvm::Value* thisBytesPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), newDataPtr, thisBytes, "vec.concat.other_dst");
    builder->CreateCall(memcpyFunc, {thisBytesPtr, otherDataPtr, otherBytes});
    builder->CreateBr(doneBB);

    builder->SetInsertPoint(doneBB);
    // The combined Vec is an independent holder of any String elements it now
    // references, so each retained element survives the original vectors' teardown.
    if (elementLLVMType && isVybStringStructType(elementLLVMType)) {
        retainStringElements(newDataPtr, newCap);
    }

    llvm::Value* newVec = llvm::UndefValue::get(vecStructType);
    newVec = builder->CreateInsertValue(newVec, newDataPtr, 0, "vec.concat.result.data");
    newVec = builder->CreateInsertValue(newVec, newCap, 1, "vec.concat.result.size");
    newVec = builder->CreateInsertValue(newVec, newCap, 2, "vec.concat.result.cap");
    m_currentLLVMValue = newVec;
}

void LLVMCodegen::handleVecContains(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::contains expects exactly 1 argument (value to search)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the search value argument
    node->arguments[0]->accept(*this);
    llvm::Value* searchValue = m_currentLLVMValue;
    if (!searchValue) {
        logError(node->loc, "Failed to evaluate search value for Vec::contains");
        return;
    }

    VYB_CDBG << "DEBUG: Vec::contains() called - searching for value" << std::endl;

    // Get the element type size (default to 8 bytes for i64)
    llvm::Type* elementLLVMType = llvm::Type::getInt64Ty(*context);
    uint64_t elementSizeBytes = 8;
    if (typeOfNode(node)) {
        // The contains() return type is Bool, not the element type
        // We need the element type from the Vec type context
    }
    // Try to infer element type from search value
    if (searchValue->getType()->isIntegerTy()) {
        // Ensure 64-bit for consistency
        if (searchValue->getType() != llvm::Type::getInt64Ty(*context)) {
            searchValue = builder->CreateSExtOrTrunc(searchValue, llvm::Type::getInt64Ty(*context), "contains.cast");
        }
        elementLLVMType = llvm::Type::getInt64Ty(*context);
        elementSizeBytes = 8;
    } else if (searchValue->getType()->isFloatingPointTy()) {
        elementLLVMType = searchValue->getType();
        llvm::DataLayout dl(module.get());
        elementSizeBytes = dl.getTypeAllocSize(elementLLVMType);
    } else if (searchValue->getType()->isPointerTy()) {
        elementLLVMType = searchValue->getType();
        elementSizeBytes = 8;
    }

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");
    llvm::Value* vecSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");

    // Generate loop: for i in 0..size, check if element[i] == searchValue
    llvm::Function* currentFunc = builder->GetInsertBlock()->getParent();
    llvm::BasicBlock* loopHeader = llvm::BasicBlock::Create(*context, "contains.loop", currentFunc);
    llvm::BasicBlock* loopBody   = llvm::BasicBlock::Create(*context, "contains.body", currentFunc);
    llvm::BasicBlock* loopNext   = llvm::BasicBlock::Create(*context, "contains.next", currentFunc);
    llvm::BasicBlock* loopEnd    = llvm::BasicBlock::Create(*context, "contains.end", currentFunc);

    // Save entry block to add incoming values to PHI nodes
    llvm::BasicBlock* entryBlock = builder->GetInsertBlock();

    // Start loop
    builder->CreateBr(loopHeader);

    // Loop header: i = PHI(0, i+1)
    builder->SetInsertPoint(loopHeader);
    llvm::PHINode* indexPhi = builder->CreatePHI(llvm::Type::getInt64Ty(*context), 2, "contains.i");
    indexPhi->addIncoming(llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), entryBlock);

    // Check: i < size
    llvm::Value* cond = builder->CreateICmpULT(indexPhi, vecSize, "contains.cond");
    builder->CreateCondBr(cond, loopBody, loopEnd);

    // Loop body: load element and compare
    builder->SetInsertPoint(loopBody);
    llvm::Value* elemSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* offset = builder->CreateMul(indexPhi, elemSize, "contains.offset");
    llvm::Value* elemPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, offset, "contains.elemptr");
    llvm::Value* elemVal = builder->CreateLoad(elementLLVMType, elemPtr, "contains.elem");

    // Compare element with searchValue
    llvm::Value* isEqual;
    if (elementLLVMType->isIntegerTy()) {
        isEqual = builder->CreateICmpEQ(elemVal, searchValue, "contains.eq");
    } else if (elementLLVMType->isFloatingPointTy()) {
        isEqual = builder->CreateFCmpOEQ(elemVal, searchValue, "contains.eq");
    } else {
        // Default: integer compare (for pointers, compare addresses)
        isEqual = builder->CreateICmpEQ(
            builder->CreatePtrToInt(elemVal, llvm::Type::getInt64Ty(*context)),
            builder->CreatePtrToInt(searchValue, llvm::Type::getInt64Ty(*context)),
            "contains.eq");
    }
    builder->CreateCondBr(isEqual, loopEnd, loopNext);

    // Loop next: i++
    builder->SetInsertPoint(loopNext);
    llvm::Value* nextIndex = builder->CreateAdd(indexPhi,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1), "contains.next_i");
    indexPhi->addIncoming(nextIndex, loopNext);
    builder->CreateBr(loopHeader);

    // End block: PHI result
    builder->SetInsertPoint(loopEnd);
    llvm::PHINode* resultPhi = builder->CreatePHI(llvm::Type::getInt1Ty(*context), 2, "contains.result");
    resultPhi->addIncoming(llvm::ConstantInt::get(llvm::Type::getInt1Ty(*context), 0), loopHeader); // false: loop ended
    resultPhi->addIncoming(llvm::ConstantInt::get(llvm::Type::getInt1Ty(*context), 1), loopBody);   // true: found

    m_currentLLVMValue = resultPhi;
}

void LLVMCodegen::handleVecRemoveAt(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::remove_at expects exactly 1 argument (index)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the index argument
    node->arguments[0]->accept(*this);
    llvm::Value* indexToRemove = m_currentLLVMValue;
    if (!indexToRemove) {
        logError(node->loc, "Failed to evaluate index for Vec::remove_at");
        return;
    }

    // #308: same index normalization -- a chained receiver leaves a `ptr` here,
    // which would fail the bounds compare and the offset multiply below.
    indexToRemove = coerceVecIndexToI64(indexToRemove);
    if (!indexToRemove) {
        logError(node->loc, "Vec::remove_at index must be an integer");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Get element type from the CallExpression's type (return type)
    llvm::Type* elementLLVMType = nullptr;
    uint64_t elementSizeBytes = 8; // Default

    if (typeOfNode(node)) {
        elementLLVMType = codegenType(typeOfNode(node).get());
        if (elementLLVMType) {
            llvm::DataLayout dataLayout(module.get());
            elementSizeBytes = dataLayout.getTypeAllocSize(elementLLVMType);
        }
    }

    if (!elementLLVMType) {
        elementLLVMType = llvm::Type::getInt64Ty(*context);
        elementSizeBytes = 8;
    }

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");

    // Load current data pointer and size
    llvm::Value* dataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.data");
    llvm::Value* currentSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");

    // Bounds check: index < size
    llvm::Value* indexInBounds = builder->CreateICmpULT(indexToRemove, currentSize, "vec.index_in_bounds");

    llvm::BasicBlock* removeBlock = llvm::BasicBlock::Create(*context, "vec.remove_valid", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(*context, "vec.remove_merge", builder->GetInsertBlock()->getParent());

    // The block that takes the out-of-bounds edge into the merge PHI.
    llvm::BasicBlock* boundsCheckBlock = builder->GetInsertBlock();
    builder->CreateCondBr(indexInBounds, removeBlock, mergeBlock);

    // Remove block - valid index
    builder->SetInsertPoint(removeBlock);

    // Calculate offset to the element being removed
    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* removeOffset = builder->CreateMul(indexToRemove, elementSize, "vec.remove_offset");
    llvm::Value* removePtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, removeOffset, "vec.remove_ptr");

    // Load the element being removed (for return value)
    llvm::Value* removedElement;
    if (elementLLVMType->isStructTy()) {
        removedElement = builder->CreateLoad(elementLLVMType, removePtr, "vec.removed_element");
    } else {
        removedElement = builder->CreateLoad(elementLLVMType, removePtr, "vec.removed_element");
    }

    // Shift elements after the removed index down by one
    // Elements to shift: size - index - 1
    llvm::Value* elementsAfter = builder->CreateSub(currentSize,
        builder->CreateAdd(indexToRemove, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1)),
        "vec.elements_after");

    // Check if there are elements to shift
    llvm::Value* hasElementsToShift = builder->CreateICmpUGT(elementsAfter,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), "vec.has_elements_to_shift");

    llvm::BasicBlock* shiftBlock = llvm::BasicBlock::Create(*context, "vec.shift", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* noShiftBlock = llvm::BasicBlock::Create(*context, "vec.no_shift", builder->GetInsertBlock()->getParent());

    builder->CreateCondBr(hasElementsToShift, shiftBlock, noShiftBlock);

    // Shift block - use memmove to shift elements
    builder->SetInsertPoint(shiftBlock);

    llvm::Value* srcOffset = builder->CreateMul(
        builder->CreateAdd(indexToRemove, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1)),
        elementSize, "vec.src_offset");
    llvm::Value* srcPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), dataPtr, srcOffset, "vec.src_ptr");
    llvm::Value* bytesToMove = builder->CreateMul(elementsAfter, elementSize, "vec.bytes_to_move");

    // Use memmove (safer than memcpy for overlapping regions)
    llvm::FunctionType* memmoveType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::PointerType::get(*context, 0), llvm::PointerType::get(*context, 0), llvm::Type::getInt64Ty(*context)},
        false
    );
    llvm::Function* memmoveFunc = module->getFunction("memmove");
    if (!memmoveFunc) {
        memmoveFunc = llvm::Function::Create(memmoveType, llvm::Function::ExternalLinkage, "memmove", module.get());
    }
    builder->CreateCall(memmoveFunc, {removePtr, srcPtr, bytesToMove});
    builder->CreateBr(noShiftBlock);

    // No shift block - just update size
    builder->SetInsertPoint(noShiftBlock);
    llvm::Value* newSize = builder->CreateSub(currentSize,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 1), "vec.new_size");
    builder->CreateStore(newSize, sizeFieldPtr);
    builder->CreateBr(mergeBlock);

    // Merge block
    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* resultPhi = builder->CreatePHI(elementLLVMType, 2, "vec.remove_result");
    resultPhi->addIncoming(removedElement, noShiftBlock);

    // For out of bounds, return zero/default value
    llvm::Value* defaultValue;
    if (elementLLVMType->isIntegerTy()) {
        defaultValue = llvm::ConstantInt::get(elementLLVMType, 0);
    } else if (elementLLVMType->isFloatingPointTy()) {
        defaultValue = llvm::ConstantFP::get(elementLLVMType, 0.0);
    } else if (elementLLVMType->isStructTy()) {
        defaultValue = llvm::ConstantAggregateZero::get(elementLLVMType);
    } else {
        defaultValue = llvm::Constant::getNullValue(elementLLVMType);
    }
    resultPhi->addIncoming(defaultValue, boundsCheckBlock);

    VYB_CDBG << "DEBUG: Vec::remove_at() called - element removed and Vec compacted" << std::endl;

    m_currentLLVMValue = resultPhi;
}

void LLVMCodegen::handleVecGetArray(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::get_array expects exactly 1 argument (pre-allocated array)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the pre-allocated array argument
    node->arguments[0]->accept(*this);
    llvm::Value* arrayPtr = m_currentLLVMValue;
    if (!arrayPtr) {
        logError(node->loc, "Failed to evaluate array argument for Vec::get_array");
        return;
    }

    // Get Vec size for bounds checking
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* vecSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");

    VYB_CDBG << "DEBUG: Vec::get_array() called - copying to pre-allocated array" << std::endl;

    // In a full implementation, this would:
    // 1. Check array size compatibility
    // 2. Copy elements from Vec storage to the provided array
    // 3. Handle bounds checking and partial copies
    // 4. Return number of elements copied

    // For now, return the number of elements that would be copied
    m_currentLLVMValue = vecSize;
}

// `v.slice(start, count)` -- a BULK element-range copy: ONE malloc + ONE memcpy, returning a fresh
// Vec that owns its buffer (length == capacity == count, clamped to the source's bounds).
//
// Why this belongs in the compiler (VybForge STEP 138): a loader that materialises per-layer vectors
// out of a flat cache was writing them element by element -- six vectors per layer, ~65,000 pushes,
// 8 ms of the decode step's per-layer budget, 272 ms/step in total. No amount of careful Vyb source
// can turn an element-wise push loop into a memcpy, so the range copy has to be a primitive. It is
// also the natural twin of `get_vec` above, which only SIMULATES the transfer.
// VybForge STEP 144: after every Vec buffer allocation, call the runtime's fixed-table tally with this source line as
// the site id. Off unless VYB_ALLOC_TRACE is set; the call is two loads and an increment when it is on, so it is cheap
// enough to leave in the hot loop while chasing a growth that has survived every other instrument.
void LLVMCodegen::emitAllocTally(llvm::Value* bytesVal, unsigned line, const std::string& filePath) {
    if (!bytesVal) return;
    // COMPILE-TIME gate (VybForge STEP 144a): with VYB_ALLOC_TRACE unset the compiler emits NOTHING, so the default
    // build is byte-for-byte what it was before this instrument existed. That matters because the runtime-gated version
    // of this call crashed the engine during the fill while the same binary without the env ran clean -- an instrument
    // that can break the program by being switched on is not safe to leave in the default code path.
    const char* e = std::getenv("VYB_ALLOC_TRACE");
    if (e == nullptr || *e == '\0') return;   // empty is NOT set (see the runtime's vyb_alloc_enabled)
    llvm::Type* i64 = llvm::Type::getInt64Ty(*context);
    llvm::Function* tally = module->getFunction("__vyb_alloc_tally");
    if (!tally) {
        llvm::FunctionType* ft = llvm::FunctionType::get(llvm::Type::getVoidTy(*context), {i64, i64}, false);
        tally = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, "__vyb_alloc_tally", module.get());
    }
    // A site id is (file hash) * 1e6 + line, so the dump can say `glm_serve.vyb:2039` instead of a bare line that is
    // ambiguous across five modules. The hash is computed here, at COMPILE time, from the node's own source path.
    uint64_t fh = 0;
    for (unsigned char ch : filePath) fh = fh * 131u + ch;
    fh &= 0xFFFFFFu;
    if (fh == 0) fh = 1;
    long site = (long)(fh * 1000000ull) + (long)(line % 1000000u);
    llvm::Function* fileFn = module->getFunction("__vyb_alloc_file");
    if (!fileFn) {
        llvm::FunctionType* fft = llvm::FunctionType::get(llvm::Type::getVoidTy(*context),
                                                          {i64, llvm::PointerType::get(*context, 0)}, false);
        fileFn = llvm::Function::Create(fft, llvm::Function::ExternalLinkage, "__vyb_alloc_file", module.get());
    }
    llvm::Value* nameStr = builder->CreateGlobalString(filePath, "tally.file");
    builder->CreateCall(fileFn, {llvm::ConstantInt::get(i64, (uint64_t)fh), nameStr});
    llvm::Value* bv = bytesVal;
    if (bv->getType() != i64) bv = builder->CreateSExtOrTrunc(bv, i64, "tally.bytes");
    builder->CreateCall(tally, {bv, llvm::ConstantInt::get(i64, (uint64_t)site)});
}

void LLVMCodegen::handleVecSlice(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 2) {
        logError(node->loc, "Vec::slice expects exactly 2 arguments (start, count)");
        m_currentLLVMValue = nullptr;
        return;
    }
    llvm::Type* elemTy = vecElementTypeFromReceiver(node);
    uint64_t stride = 8;
    if (elemTy) {
        llvm::DataLayout dataLayout(module.get());
        stride = dataLayout.getTypeAllocSize(elemTy);
        if (stride == 0) stride = 8;
    }
    llvm::Type* i64 = llvm::Type::getInt64Ty(*context);
    llvm::Type* ptrTy = llvm::PointerType::get(*context, 0);

    node->arguments[0]->accept(*this);
    llvm::Value* startV = m_currentLLVMValue;
    if (!startV) { m_currentLLVMValue = nullptr; return; }
    if (startV->getType()->isIntegerTy() && startV->getType() != i64)
        startV = builder->CreateSExtOrTrunc(startV, i64, "slice.start");
    node->arguments[1]->accept(*this);
    llvm::Value* countV = m_currentLLVMValue;
    if (!countV) { m_currentLLVMValue = nullptr; return; }
    if (countV->getType()->isIntegerTy() && countV->getType() != i64)
        countV = builder->CreateSExtOrTrunc(countV, i64, "slice.count");

    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "slice.size_ptr");
    llvm::Value* srcLen = builder->CreateLoad(i64, sizeFieldPtr, "slice.len");
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "slice.data_ptr");
    llvm::Value* srcData = builder->CreateLoad(ptrTy, dataFieldPtr, "slice.data");

    llvm::Value* zero = llvm::ConstantInt::get(i64, 0);
    // start = min(max(start, 0), len)
    llvm::Value* startClamped = builder->CreateSelect(
        builder->CreateICmpSLT(startV, zero), zero, startV, "slice.start_pos");
    startClamped = builder->CreateSelect(
        builder->CreateICmpSGT(startClamped, srcLen), srcLen, startClamped, "slice.start_in");
    // count = max(min(count, len - start), 0)
    llvm::Value* avail = builder->CreateSub(srcLen, startClamped, "slice.avail");
    llvm::Value* countClamped = builder->CreateSelect(
        builder->CreateICmpSGT(countV, avail), avail, countV, "slice.count_in");
    countClamped = builder->CreateSelect(
        builder->CreateICmpSLT(countClamped, zero), zero, countClamped, "slice.count_pos");

    llvm::Value* bytes = builder->CreateMul(
        countClamped, llvm::ConstantInt::get(i64, stride), "slice.bytes");
    // malloc(0) is implementation-defined; always hand back a real (possibly unused) slot.
    llvm::Value* allocBytes = builder->CreateSelect(
        builder->CreateICmpEQ(countClamped, zero),
        llvm::ConstantInt::get(i64, stride), bytes, "slice.alloc_bytes");

    llvm::FunctionType* mallocType = llvm::FunctionType::get(ptrTy, {i64}, false);
    llvm::Function* mallocFunc = module->getFunction("malloc");
    if (!mallocFunc)
        mallocFunc = llvm::Function::Create(mallocType, llvm::Function::ExternalLinkage, "malloc", module.get());
    llvm::Value* fresh = builder->CreateCall(mallocFunc, {allocBytes}, "slice.fresh");
    emitAllocTally(allocBytes, node->loc.line, node->loc.filePath);

    llvm::FunctionType* memcpyType = llvm::FunctionType::get(ptrTy, {ptrTy, ptrTy, i64}, false);
    llvm::Function* memcpyFunc = module->getFunction("memcpy");
    if (!memcpyFunc)
        memcpyFunc = llvm::Function::Create(memcpyType, llvm::Function::ExternalLinkage, "memcpy", module.get());
    llvm::Value* srcOffBytes = builder->CreateMul(
        startClamped, llvm::ConstantInt::get(i64, stride), "slice.src_off");
    llvm::Value* srcPtr = builder->CreateGEP(llvm::Type::getInt8Ty(*context), srcData, srcOffBytes, "slice.src");
    // Guard the memcpy on a non-zero byte count: passing 0 bytes with a null-ish pointer is legal but
    // some callers pass an empty Vec whose data pointer is still the empty-singleton.
    llvm::BasicBlock* doCopyBB = llvm::BasicBlock::Create(*context, "slice.copy", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* afterBB = llvm::BasicBlock::Create(*context, "slice.after");
    builder->CreateCondBr(builder->CreateICmpUGT(bytes, zero), doCopyBB, afterBB);
    builder->SetInsertPoint(doCopyBB);
    builder->CreateCall(memcpyFunc, {fresh, srcPtr, bytes});
    builder->CreateBr(afterBB);
    afterBB->insertInto(builder->GetInsertBlock()->getParent());
    builder->SetInsertPoint(afterBB);

    llvm::Value* out = llvm::UndefValue::get(vecStructType);
    out = builder->CreateInsertValue(out, fresh, 0, "slice.ptr");
    out = builder->CreateInsertValue(out, countClamped, 1, "slice.slen");
    out = builder->CreateInsertValue(out, countClamped, 2, "slice.scap");
    m_currentLLVMValue = out;
}

// `get_vec` was a SILENT STUB: it set the destination Vec's size field and copied no data, so a caller
// that reached for a bulk transfer got a correctly-sized Vec full of whatever the allocator handed back --
// the worst kind of wrong answer. There is exactly one honest implementation now, `slice(start, count)`.
void LLVMCodegen::handleVecGetVec(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    // The old body was a SILENT STUB: it stored the source's size into the destination's size field and copied no
    // data, so a caller that reached for a bulk transfer got a correctly-sized Vec full of whatever the allocator
    // handed back. Bulk ranges have one honest implementation now -- `slice(start, count)` -- and this name fails
    // loudly rather than lying. Kept as a named method (rather than dropped from the dispatch) so the error is a
    // compile error with the fix in its message, not "Unknown Vec method".
    logError(node->loc, "Vec::get_vec is not implemented (it never copied data); use v.slice(start, count)");
    m_currentLLVMValue = nullptr;
    (void)vecPtr;
    (void)vecStructType;
}

void LLVMCodegen::handleVecResize(vyb::ast::CallExpression* node, llvm::Value* vecPtr, llvm::Type* vecStructType) {
    if (node->arguments.size() != 1) {
        logError(node->loc, "Vec::resize expects exactly 1 argument (new_capacity)");
        m_currentLLVMValue = nullptr;
        return;
    }

    // Evaluate the new capacity argument
    node->arguments[0]->accept(*this);
    llvm::Value* newCapacity = m_currentLLVMValue;
    if (!newCapacity) {
        logError(node->loc, "Failed to evaluate new_capacity for Vec::resize");
        return;
    }

    // Get element type - try to infer from context or default to i64
    llvm::Type* elementType = llvm::Type::getInt64Ty(*context);
    uint64_t elementSizeBytes = 8;

    // Try to get actual element type from Vec type parameter if available
    // For now, use default since we don't have full type parameter tracking yet
    llvm::DataLayout dataLayout(module.get());

    // Get pointers to struct fields
    llvm::Value* dataFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 0, "vec.data_ptr");
    llvm::Value* sizeFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 1, "vec.size_ptr");
    llvm::Value* capFieldPtr = builder->CreateStructGEP(vecStructType, vecPtr, 2, "vec.cap_ptr");

    // Load current values
    llvm::Value* oldDataPtr = builder->CreateLoad(llvm::PointerType::get(*context, 0), dataFieldPtr, "vec.old_data");
    llvm::Value* currentSize = builder->CreateLoad(llvm::Type::getInt64Ty(*context), sizeFieldPtr, "vec.size");
    llvm::Value* currentCap = builder->CreateLoad(llvm::Type::getInt64Ty(*context), capFieldPtr, "vec.old_cap");

    // Check if newCapacity > 0
    llvm::Value* hasCapacity = builder->CreateICmpUGT(newCapacity, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), "vec.has_capacity");

    llvm::BasicBlock* allocBlock = llvm::BasicBlock::Create(*context, "vec.resize_alloc", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* freeBlock = llvm::BasicBlock::Create(*context, "vec.resize_free", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* mergeBlock = llvm::BasicBlock::Create(*context, "vec.resize_merge", builder->GetInsertBlock()->getParent());

    builder->CreateCondBr(hasCapacity, allocBlock, freeBlock);

    // Alloc block - allocate new storage
    builder->SetInsertPoint(allocBlock);

    llvm::Value* elementSize = llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), elementSizeBytes);
    llvm::Value* allocSize = builder->CreateMul(newCapacity, elementSize, "vec.alloc_size");

    // Call malloc
    llvm::FunctionType* mallocType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::Type::getInt64Ty(*context)},
        false
    );
    llvm::Function* mallocFunc = module->getFunction("malloc");
    if (!mallocFunc) {
        mallocFunc = llvm::Function::Create(mallocType, llvm::Function::ExternalLinkage, "malloc", module.get());
    }
    llvm::Value* newDataPtr = builder->CreateCall(mallocFunc, {allocSize}, "vec.new_data");

    // Copy existing data if there is any (copy min(size, newCapacity) elements)
    llvm::Value* elementsToCopy = builder->CreateSelect(
        builder->CreateICmpULT(currentSize, newCapacity),
        currentSize,
        newCapacity,
        "vec.elements_to_copy"
    );

    llvm::Value* hasOldData = builder->CreateICmpNE(oldDataPtr,
        llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0)), "vec.has_old_data");
    llvm::Value* hasCopyData = builder->CreateAnd(hasOldData,
        builder->CreateICmpUGT(elementsToCopy, llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0)),
        "vec.has_copy_data");

    llvm::BasicBlock* copyBlock = llvm::BasicBlock::Create(*context, "vec.resize_copy", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* noCopyBlock = llvm::BasicBlock::Create(*context, "vec.resize_no_copy", builder->GetInsertBlock()->getParent());

    builder->CreateCondBr(hasCopyData, copyBlock, noCopyBlock);

    // Copy block
    builder->SetInsertPoint(copyBlock);
    llvm::Value* copySize = builder->CreateMul(elementsToCopy, elementSize, "vec.copy_size");
    llvm::FunctionType* memcpyType = llvm::FunctionType::get(
        llvm::PointerType::get(*context, 0),
        {llvm::PointerType::get(*context, 0), llvm::PointerType::get(*context, 0), llvm::Type::getInt64Ty(*context)},
        false
    );
    llvm::Function* memcpyFunc = module->getFunction("memcpy");
    if (!memcpyFunc) {
        memcpyFunc = llvm::Function::Create(memcpyType, llvm::Function::ExternalLinkage, "memcpy", module.get());
    }
    builder->CreateCall(memcpyFunc, {newDataPtr, oldDataPtr, copySize});
    builder->CreateBr(noCopyBlock);

    // No copy block - free old data and update Vec
    builder->SetInsertPoint(noCopyBlock);

    // Free old data if it exists
    llvm::BasicBlock* freeOldBlock = llvm::BasicBlock::Create(*context, "vec.resize_free_old", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* noFreeBlock = llvm::BasicBlock::Create(*context, "vec.resize_no_free", builder->GetInsertBlock()->getParent());

    builder->CreateCondBr(hasOldData, freeOldBlock, noFreeBlock);

    builder->SetInsertPoint(freeOldBlock);
    llvm::FunctionType* freeType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(*context),
        {llvm::PointerType::get(*context, 0)},
        false
    );
    llvm::Function* freeFunc = module->getFunction("__vyb_pool_free");
    if (!freeFunc) {
        freeFunc = llvm::Function::Create(freeType, llvm::Function::ExternalLinkage, "__vyb_pool_free", module.get());
    }
    builder->CreateCall(freeFunc, {oldDataPtr});
    builder->CreateBr(noFreeBlock);

    builder->SetInsertPoint(noFreeBlock);
    builder->CreateStore(newDataPtr, dataFieldPtr);
    builder->CreateStore(newCapacity, capFieldPtr);
    // Update size to min(currentSize, newCapacity)
    builder->CreateStore(elementsToCopy, sizeFieldPtr);
    builder->CreateBr(mergeBlock);

    // Free block - newCapacity is 0, free everything
    builder->SetInsertPoint(freeBlock);
    llvm::BasicBlock* freeClearBlock = llvm::BasicBlock::Create(*context, "vec.resize_clear", builder->GetInsertBlock()->getParent());
    llvm::BasicBlock* noFreeClearBlock = llvm::BasicBlock::Create(*context, "vec.resize_no_clear", builder->GetInsertBlock()->getParent());

    llvm::Value* hasDataToFree = builder->CreateICmpNE(oldDataPtr,
        llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0)), "vec.has_data_to_free");
    builder->CreateCondBr(hasDataToFree, freeClearBlock, noFreeClearBlock);

    builder->SetInsertPoint(freeClearBlock);
    llvm::Function* freeFunc2 = module->getFunction("__vyb_pool_free");
    if (!freeFunc2) {
        llvm::FunctionType* freeType2 = llvm::FunctionType::get(
            llvm::Type::getVoidTy(*context),
            {llvm::PointerType::get(*context, 0)},
            false
        );
        freeFunc2 = llvm::Function::Create(freeType2, llvm::Function::ExternalLinkage, "__vyb_pool_free", module.get());
    }
    builder->CreateCall(freeFunc2, {oldDataPtr});
    builder->CreateBr(noFreeClearBlock);

    builder->SetInsertPoint(noFreeClearBlock);
    builder->CreateStore(llvm::ConstantPointerNull::get(llvm::PointerType::get(*context, 0)), dataFieldPtr);
    builder->CreateStore(llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), sizeFieldPtr);
    builder->CreateStore(llvm::ConstantInt::get(llvm::Type::getInt64Ty(*context), 0), capFieldPtr);
    builder->CreateBr(mergeBlock);

    // Merge block
    builder->SetInsertPoint(mergeBlock);

    VYB_CDBG << "DEBUG: Vec::resize() called - Vec resized" << std::endl;

    // Return void
    m_currentLLVMValue = nullptr;
}

void LLVMCodegen::handleVecMethodOnValue(vyb::ast::CallExpression* node, llvm::Value* vecValue, const std::string& methodName, vyb::ast::Expression* objectExpr) {
    // Handle Vec method calls when we have the Vec value directly (not just a name)
    // This is used for calls like tree.nodes.push() where tree.nodes is a member expression

    llvm::Value* vecPtr = vecValue;

    // Check if the value is a pointer
    if (!vecPtr->getType()->isPointerTy()) {
        // If it's a value (not a pointer), we need to create a temporary alloca and store it
        llvm::Type* vecType = vecPtr->getType();
        llvm::Value* tempAlloca = builder->CreateAlloca(vecType, nullptr, "vec.temp");
        builder->CreateStore(vecPtr, tempAlloca);
        vecPtr = tempAlloca;
    }

    // Define Vec struct type: { ptr, i64, i64 }
    std::vector<llvm::Type*> vecFields = {
        llvm::PointerType::get(*context, 0), // ptr to elements
        llvm::Type::getInt64Ty(*context),    // size
        llvm::Type::getInt64Ty(*context)     // capacity
    };
    llvm::Type* vecStructType = llvm::StructType::get(*context, vecFields, false);

    // Dispatch to the appropriate handler
    if (methodName == "push") {
        handleVecPush(node, vecPtr, vecStructType);
    } else if (methodName == "pop") {
        handleVecPop(node, vecPtr, vecStructType);
    } else if (methodName == "len") {
        handleVecLen(node, vecPtr, vecStructType);
    } else if (methodName == "get") {
        handleVecGet(node, vecPtr, vecStructType);
    } else if (methodName == "last" || methodName == "peek") {
        handleVecLast(node, vecPtr, vecStructType);
    } else if (methodName == "push_array") {
        handleVecPushArray(node, vecPtr, vecStructType);
    } else if (methodName == "to_array") {
        handleVecToArray(node, vecPtr, vecStructType);
    } else if (methodName == "clear") {
        handleVecClear(node, vecPtr, vecStructType);
    } else if (methodName == "is_empty") {
        handleVecIsEmpty(node, vecPtr, vecStructType);
    } else if (methodName == "capacity") {
        handleVecCapacity(node, vecPtr, vecStructType);
    } else if (methodName == "concat") {
        handleVecConcat(node, vecPtr, vecStructType);
    } else if (methodName == "set") {
        handleVecSet(node, vecPtr, vecStructType);
    } else if (methodName == "contains") {
        handleVecContains(node, vecPtr, vecStructType);
    } else if (methodName == "remove_at" || methodName == "remove") {
        handleVecRemoveAt(node, vecPtr, vecStructType);
    } else if (methodName == "resize") {
        handleVecResize(node, vecPtr, vecStructType);
    } else if (methodName == "get_array") {
        handleVecGetArray(node, vecPtr, vecStructType);
    } else if (methodName == "get_vec") {
        handleVecGetVec(node, vecPtr, vecStructType);
    } else {
        logError(node->loc, "Unknown Vec method: " + methodName);
        m_currentLLVMValue = nullptr;
    }
}

} // namespace vyb
