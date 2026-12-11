#ifndef LIQUID_PARSE_CONTEXT_H
#define LIQUID_PARSE_CONTEXT_H

#include <ruby.h>
#include <stdbool.h>

void liquid_define_parse_context(void);
VALUE parse_context_get_document_body(VALUE self);
bool parse_context_preserve_scanner(VALUE self);

#endif
