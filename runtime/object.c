// Class instances (§10): allocation, freeing, deep copy, freezing and printing.
//
// An object is the header followed by its fields, base class fields first (generated code
// reads and writes them directly). Its type info is an AlderClassInfo, which tells the runtime
// where the fields holding counted references are; it doesn't need to know anything else
// about the fields. Objects can form cycles, so every walk here copes with them: a deep copy
// remembers each object before copying its fields, and freezing stops at frozen objects.
// (A cycle's counts never reach zero: the cycle collector, gc.c, frees those.)
#include "internal.h"

#include <stdio.h>
#include <string.h>

static const AlderClassInfo* class_info(const AlderObject* obj) { return (const AlderClassInfo*)obj->type; }

static AlderObject** field_ref(AlderObject* obj, int64_t i) {
    return (AlderObject**)((char*)obj + class_info(obj)->ref_offsets[i]);
}

AlderObject* alder_object_new(const AlderTypeInfo* type) {
    // Fields start zeroed: counted ones are null (releasing null does nothing) until set.
    AlderObject* obj = rt_alloc_object(type, (size_t)type->elem_size);
    memset((char*)obj + sizeof(AlderObject), 0, (size_t)type->elem_size - sizeof(AlderObject));
    return obj;
}

void alder_object_init_stack(AlderObject* obj, const AlderTypeInfo* type) {
    // Nothing that outlives the frame refers to it (the compiler checked), so it can't be part
    // of a cycle through the heap, and the collector needn't know it.
    obj->rc = 1;
    obj->gc_prev = NULL;
    obj->gc_next = NULL;
    obj->type = type;
    obj->flags = ALDER_OBJ_STACK;
    obj->reserved = 0;
    memset((char*)obj + sizeof(AlderObject), 0, (size_t)type->elem_size - sizeof(AlderObject));
}

__attribute__((noinline)) void rt_object_drop(AlderObject* obj) {
    const AlderClassInfo* info = class_info(obj);
    if (!info->drop || (obj->flags & ALDER_OBJ_DROPPED)) return;
    obj->flags |= ALDER_OBJ_DROPPED;
    // While `__del__` runs the object is counted once (by this call), so what it does with
    // `self` balances out; anything left counted means it stored `self` somewhere.
    int64_t rc = __atomic_load_n(&obj->rc, __ATOMIC_RELAXED);
    __atomic_store_n(&obj->rc, rc + 1, __ATOMIC_RELAXED);
    info->drop(obj);
    if (__atomic_load_n(&obj->rc, __ATOMIC_ACQUIRE) != rc + 1) {
        char msg[256];
        int n = snprintf(msg, sizeof msg,
                         "`__del__` of `%s` kept the object alive (it stored `self` where it's still used)",
                         info->base.name);
        alder_panic(msg, n, NULL);
    }
    __atomic_store_n(&obj->rc, rc, __ATOMIC_RELAXED);
}

void rt_object_free_fields(AlderObject* obj) {
    const AlderClassInfo* info = class_info(obj);
    if (__builtin_expect(info->drop != NULL, 0)) rt_object_drop(obj); // first, so `__del__` sees it whole
    for (int64_t i = 0; i < info->ref_count; ++i) rt_release(*field_ref(obj, i));
}

AlderObject* rt_object_deep_copy(AlderObject* obj, CopyMemo* memo) {
    const AlderClassInfo* info = class_info(obj);
    if (info->copy) { // the class's own `__copy__`
        AlderObject* copy = info->copy(obj);
        rt_memo_put(memo, obj, copy);
        return copy;
    }
    size_t size = (size_t)info->base.elem_size;
    AlderObject* copy = rt_alloc_object(&info->base, size);
    memcpy((char*)copy + sizeof(AlderObject), (char*)obj + sizeof(AlderObject), size - sizeof(AlderObject));
    // Remembered before its fields are copied, so a cycle back to `obj` finds this copy.
    rt_memo_put(memo, obj, copy);
    for (int64_t i = 0; i < info->ref_count; ++i) {
        AlderObject** slot = field_ref(copy, i);
        if (*slot) *slot = rt_deep_copy(*slot, memo, 1);
    }
    return copy;
}

int rt_object_deeply_unique(const AlderObject* obj) {
    const AlderClassInfo* info = class_info(obj);
    if (info->copy) return 0; // a class with `__copy__` is always copied through it
    for (int64_t i = 0; i < info->ref_count; ++i) {
        AlderObject* field = *(AlderObject**)((char*)obj + info->ref_offsets[i]);
        if (field && !rt_deeply_unique(field)) return 0;
    }
    return 1;
}

void rt_object_freeze(AlderObject* obj) {
    const AlderClassInfo* info = class_info(obj);
    for (int64_t i = 0; i < info->ref_count; ++i) {
        AlderObject* field = *field_ref(obj, i);
        if (field) rt_freeze(field);
    }
}

void alder_buf_object(AlderBuf* buf, AlderObject* obj) {
    const AlderClassInfo* info = class_info(obj);
    if (info->str) { // `__str__`, as defined by the object's own class
        AlderString* s = info->str(obj);
        alder_buf_str(buf, s);
        rt_release(&s->header);
        return;
    }
    alder_buf_lit(buf, "<", 1);
    alder_buf_lit(buf, info->base.name, (int64_t)strlen(info->base.name));
    alder_buf_lit(buf, " object>", 8);
}
