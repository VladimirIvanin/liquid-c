#if !defined(LIQUID_BLOCK_H)
#define LIQUID_BLOCK_H

#include "document_body.h"

typedef struct block_body {
    bool compiled;

    union {
        struct {
            document_body_entry_t document_body_entry;
            VALUE nodelist;
        } compiled;
        struct {
            VALUE parse_context;
            VALUE token_source;
            vm_assembler_pool_t *vm_assembler_pool;
            bool blank;
            unsigned int render_score;
            vm_assembler_t *code;
            bool discardable;
            bool discarded;
            size_t discard_buffer_size;
            long discard_constants_len;
            size_t discard_serial;
        } intermediate;
    } as;
} block_body_t;

void liquid_define_block_body(void);

static inline uint8_t *block_body_instructions_ptr(block_body_header_t *body)
{
    return ((uint8_t *)body) + body->instructions_offset;
}

#endif
