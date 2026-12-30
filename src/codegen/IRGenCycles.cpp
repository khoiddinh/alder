// Which objects the cycle collector tracks (§15).
//
// Objects can only form a cycle through their types: an object of type A can (eventually) refer
// to itself only if A's fields, elements or values lead back to A. So the compiler builds a
// graph of the kinds of heap object (each list, map and set type, each class, each struct that
// gets boxed as an interface value) with an edge for each kind of object one can refer to
// directly, and marks the kinds that lie on a cycle with ALDER_TYPE_GC. Everything else (lists
// of numbers or strings, a class whose fields can't lead back to it, which is most classes) is
// never tracked and costs the collector nothing.
//
// A reference typed as a class can hold a subclass, and one typed as an interface any class or
// struct implementing it, so those edges go to every such kind.
#include "codegen/IRGen.h"

#include <llvm/Support/Casting.h>

#include <set>

using llvm::cast;

namespace alder {

void IRGen::heapTargets(const Type* type, std::vector<HeapNode>& out) {
    switch (type->kind) {
    case TypeKind::List:
    case TypeKind::Map:
    case TypeKind::Set: out.push_back({type, nullptr}); return;
    case TypeKind::View: out.push_back({checker_.types().list(type->elem), nullptr}); return; // a view holds its list
    case TypeKind::Optional: heapTargets(type->elem, out); return;
    case TypeKind::Tuple:
        for (const Type* e : type->elems) heapTargets(e, out);
        return;
    case TypeKind::Class:
        if (type->isStruct()) { // held inline
            for (const Type* f : recordFields(type)) heapTargets(f, out);
            return;
        }
        for (const Symbol* cls : heapClasses_)
            if (checker_.isSubclass(cls, type->decl)) out.push_back({nullptr, cls});
        return;
    case TypeKind::Interface:
        for (const Symbol* cls : heapClasses_)
            if (checker_.implements(cls, type->decl)) out.push_back({nullptr, cls});
        for (const Symbol* s : heapStructs_)
            if (checker_.implements(s, type->decl)) out.push_back({nullptr, s}); // boxed
        return;
    default: return; // numbers, strings (which hold nothing), ...
    }
}

std::vector<IRGen::HeapNode> IRGen::heapChildren(HeapNode node) {
    std::vector<HeapNode> out;
    if (const Type* type = node.first) {
        if (type->is(TypeKind::Map)) heapTargets(type->key, out);
        heapTargets(type->elem, out);
        return out;
    }
    const Symbol* sym = node.second;
    auto* decl = cast<ClassDecl>(sym->decl);
    if (decl->isStruct) {
        for (const Type* f : recordFields(checker_.typeOf(sym))) heapTargets(f, out);
        return out;
    }
    for (const Symbol* s = sym; s; s = s->base)
        for (FieldDecl* f : cast<ClassDecl>(s->decl)->fields)
            if (!f->isStatic && f->symbol) heapTargets(f->symbol->type, out);
    return out;
}

bool IRGen::mayFormCycle(HeapNode node) {
    auto it = cyclic_.find(node);
    if (it != cyclic_.end()) return it->second;
    // Can `node` reach itself?
    std::set<HeapNode> seen;
    std::vector<HeapNode> work = heapChildren(node);
    bool found = false;
    while (!work.empty() && !found) {
        HeapNode next = work.back();
        work.pop_back();
        if (next == node) found = true;
        if (!seen.insert(next).second) continue;
        for (HeapNode child : heapChildren(next)) work.push_back(child);
    }
    return cyclic_[node] = found;
}

} // namespace alder
