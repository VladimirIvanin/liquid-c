#ifndef LIQUID_PARSE_CONTEXT_H
#define LIQUID_PARSE_CONTEXT_H

#include <ruby.h>
#include <stdbool.h>

void liquid_define_parse_context(void);
VALUE parse_context_get_document_body(VALUE self);
bool native_plain_tag_registry(VALUE tags);
void parse_context_check_tags(VALUE self, VALUE document, VALUE source, bool liquid_tag);
bool parse_context_preserve_scanner(VALUE self);

#endif
