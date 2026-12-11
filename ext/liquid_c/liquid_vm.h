#ifndef VM_H
#define VM_H

#include <ruby.h>
#include "block.h"
#include "vm_assembler.h"
#include "context.h"

typedef struct vm_variable_frame {
    struct vm_variable_frame *previous;
    VALUE previous_fiber;
    VALUE variable;
    const uint8_t *instructions;
    const VALUE *constants;
    const VALUE *nodelist;
    size_t max_stack_size;
} vm_variable_frame_t;

typedef struct vm {
    c_buffer_t stack;
    bool invoking_filter;
    unsigned long context_generation;
    unsigned long context_revision;
    // Frames live on the machine stack of the fiber that created them. The
    // owning fiber is recorded so a frame left behind by an abandoned fiber is
    // never dereferenced from another fiber.
    vm_variable_frame_t *variable_frame;
    VALUE variable_frame_fiber;
    // The value stack is shared by every render of a context. Only the fiber
    // that entered it first may use it until it has fully unwound.
    VALUE stack_fiber;
    unsigned long stack_depth;
    context_t context;
} vm_t;

void liquid_define_vm(void);
vm_t *vm_cached_for_context(VALUE context);
vm_t *vm_from_context(VALUE context);
void liquid_vm_render(block_body_header_t *block, const VALUE *const_ptr, VALUE context, VALUE output,
    const VALUE *nodelist, document_body_t *document);
void liquid_vm_next_instruction(const uint8_t **ip_ptr);
bool liquid_vm_filtering(VALUE context);
VALUE liquid_vm_evaluate(VALUE context, vm_assembler_t *code);

#endif
