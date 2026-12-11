#include <ruby.h>
#include <stdalign.h>
#include "liquid.h"
#include "vm_assembler.h"
#include "document_body.h"

static VALUE cLiquidCDocumentBody, empty_constants;

static void document_body_mark(void *ptr)
{
    document_body_t *body = ptr;
    /* When Liquid::C::BlockBody#freeze is called, it calls
     * document_body_write_block_body which sets the document_body_entry but
     * does not yet set the compiled flag to true. During this time, the only
     * reference to this Liquid::C::DocumentBody object is in the instance
     * variables of the parse_context which is marked movable by Ruby. This
     * causes the self reference here to be moved by compaction causing it to
     * point to an incorrect object. */
    rb_gc_mark(body->self);
    rb_gc_mark(body->constants);
    rb_gc_mark(body->assembler_pool);
    rb_gc_mark(body->object_rendered_variables);
}

static void document_body_free(void *ptr)
{
    document_body_t *body = ptr;
    c_buffer_free(&body->buffer);
    c_buffer_free(&body->invalid_serials);
    xfree(body);
}

static size_t document_body_memsize(const void *ptr)
{
    const document_body_t *body = ptr;
    return sizeof(document_body_t) + c_buffer_capacity(&body->buffer) + c_buffer_capacity(&body->invalid_serials);
}

const rb_data_type_t document_body_data_type = {
    "liquid_document_body",
    { document_body_mark, document_body_free, document_body_memsize },
    NULL, NULL, RUBY_TYPED_FREE_IMMEDIATELY
};

static VALUE document_body_allocate(VALUE klass)
{
    document_body_t *body;

    VALUE obj = TypedData_Make_Struct(klass, document_body_t, &document_body_data_type, body);
    body->self = obj;
    body->frontend_cache_size = -1;
    body->constants = empty_constants;
    body->assembler_pool = Qfalse;
    body->object_rendered_variables = Qnil;
    body->buffer = c_buffer_init();
    body->invalid_serials = c_buffer_init();

    return obj;
}

#define DocumentBody_Get_Struct(obj, sval) TypedData_Get_Struct(obj, document_body_t, &document_body_data_type, sval)

vm_assembler_pool_t *document_body_take_assembler_pool(VALUE self)
{
    document_body_t *body;
    DocumentBody_Get_Struct(self, body);
    VALUE obj = body->assembler_pool;
    if (obj == Qfalse) {
        // The first body has no predecessor to recycle. Allocate a pool
        // only if another body is constructed in this parse.
        body->assembler_pool = Qnil;
        return NULL;
    }

    if (NIL_P(obj)) {
        obj = vm_assembler_pool_new();
        body->assembler_pool = obj;
    }

    vm_assembler_pool_t *pool;
    VMAssemblerPool_Get_Struct(obj, pool);
    RB_GC_GUARD(self);
    return pool;
}

bool document_body_cache_stable(VALUE self, long size)
{
    if (RB_OBJ_FROZEN(self)) return false;
    document_body_t *body;
    DocumentBody_Get_Struct(self, body);
    bool stable = body->frontend_cache_size == size;
    body->frontend_cache_size = size;
    return stable;
}

void document_body_checkpoint(VALUE self, size_t *buffer_size, long *constants_len, size_t *serial)
{
    document_body_t *body;
    DocumentBody_Get_Struct(self, body);
    *buffer_size = c_buffer_size(&body->buffer);
    *constants_len = RARRAY_LEN(body->constants);
    *serial = body->next_serial;
}

void document_body_truncate(VALUE self, size_t buffer_size, long constants_len, size_t serial)
{
    document_body_t *body;
    DocumentBody_Get_Struct(self, body);
    assert(!RB_OBJ_FROZEN(self));
    assert(buffer_size <= c_buffer_size(&body->buffer));
    assert(constants_len <= RARRAY_LEN(body->constants));
    assert(serial <= body->next_serial);
    if (serial < body->next_serial)
        c_buffer_reserve_for_write(&body->invalid_serials, sizeof(serial_range_t));
    if (RARRAY_LEN(body->constants) != constants_len)
        rb_ary_resize(body->constants, constants_len);
    if (serial < body->next_serial) {
        serial_range_t range = { serial + 1, body->next_serial };
        // An enclosing case invalidates every range recorded since its checkpoint.
        serial_range_t *start = (serial_range_t *)body->invalid_serials.data;
        serial_range_t *end = (serial_range_t *)body->invalid_serials.data_end;
        while (end > start && end[-1].first >= range.first) end--;
        body->invalid_serials.data_end = (uint8_t *)end;
        c_buffer_write(&body->invalid_serials, &range, sizeof(range));
    }
    if (buffer_size == 0) c_buffer_free(&body->buffer);
    else body->buffer.data_end = body->buffer.data + buffer_size;
}

void document_body_finish(VALUE self)
{
    document_body_t *body;
    DocumentBody_Get_Struct(self, body);
    if (RTEST(body->assembler_pool)) {
        vm_assembler_pool_t *pool;
        VMAssemblerPool_Get_Struct(body->assembler_pool, pool);
        vm_assembler_pool_clear(pool);
        body->assembler_pool = Qnil;
    }
    size_t size = c_buffer_size(&body->buffer);
    size_t capacity = c_buffer_capacity(&body->buffer);
    if (capacity - size > 65536 && capacity - size > size / 4) {
        if (size) {
            body->buffer.data = xrealloc(body->buffer.data, size);
            body->buffer.data_end = body->buffer.data + size;
            body->buffer.capacity_end = body->buffer.data_end;
        } else {
            c_buffer_free(&body->buffer);
        }
    }
    rb_ary_freeze(body->constants);
    rb_obj_freeze(self);
}

VALUE document_body_new_instance(void)
{
    return rb_class_new_instance(0, NULL, cLiquidCDocumentBody);
}

document_body_entry_t document_body_write_block_body(VALUE self, bool blank, uint32_t render_score, vm_assembler_t *code)
{
    assert(!RB_OBJ_FROZEN(self));

    document_body_t *body;
    DocumentBody_Get_Struct(self, body);

    size_t instructions_bytes = c_buffer_size(&code->instructions);
    size_t constants_bytes = c_buffer_size(&code->constants);
    assert(constants_bytes % sizeof(VALUE) == 0);
    size_t constants_len = constants_bytes / sizeof(VALUE);
    size_t constants_offset = (size_t)RARRAY_LEN(body->constants);
    if (instructions_bytes > UINT32_MAX || constants_offset > UINT32_MAX ||
        constants_len > UINT32_MAX - constants_offset)
        rb_raise(rb_eRangeError, "Liquid document exceeds bytecode representation");
    if (body->next_serial == SIZE_MAX)
        rb_raise(rb_eRangeError, "Too many Liquid block bodies");

    size_t old_size = c_buffer_size(&body->buffer);
    size_t alignment = alignof(block_body_header_t);
    size_t padding = (alignment - old_size % alignment) % alignment;
    if (padding > SIZE_MAX - sizeof(block_body_header_t) ||
        instructions_bytes > SIZE_MAX - padding - sizeof(block_body_header_t))
        rb_raise(rb_eNoMemError, "Liquid document size overflow");

    // Reserve the entire entry before appending constants, which can raise.
    size_t entry_size = padding + sizeof(block_body_header_t) + instructions_bytes;
    vm_assembler_allocation_checkpoint();
    c_buffer_reserve_for_write(&body->buffer, entry_size);

    vm_assembler_allocation_checkpoint();
    if (constants_len > 0) {
        if (body->constants == empty_constants) {
            body->constants = rb_ary_new_from_values((long)constants_len, (VALUE *)code->constants.data);
        } else {
            rb_ary_cat(body->constants, (VALUE *)code->constants.data, (long)constants_len);
        }
    }

    uint8_t *entry = body->buffer.data_end;
    if (padding) memset(entry, 0, padding);
    size_t buffer_offset = old_size + padding;
    block_body_header_t *header = (block_body_header_t *)(entry + padding);
    *header = (block_body_header_t) {
        .instructions_offset = sizeof(*header),
        .instructions_bytes = (uint32_t)instructions_bytes,
        .constants_offset = (uint32_t)constants_offset,
        .constants_len = (uint32_t)constants_len,
        .flags = blank ? BLOCK_BODY_HEADER_FLAG_BLANK : 0,
        .render_score = render_score,
        .max_stack_size = code->max_stack_size,
    };
    memcpy(header + 1, code->instructions.data, instructions_bytes);
    body->buffer.data_end += entry_size;

    return (document_body_entry_t) { .body = body, .buffer_offset = buffer_offset,
        .serial = ++body->next_serial };
}

void liquid_define_document_body(void)
{
    cLiquidCDocumentBody = rb_define_class_under(mLiquidC, "DocumentBody", rb_cObject);
    rb_global_variable(&cLiquidCDocumentBody);
    rb_define_alloc_func(cLiquidCDocumentBody, document_body_allocate);

    empty_constants = rb_ary_freeze(rb_ary_new());
    rb_global_variable(&empty_constants);
}
