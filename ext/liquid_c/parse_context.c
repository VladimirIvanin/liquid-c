#include "parse_context.h"
#include "document_body.h"

static ID id_document_body, id_environment, id_tags, id_preserve_scanner;
static VALUE environment_class, standard_tags;

static int check_standard_tag(VALUE name, VALUE tag, VALUE compatible)
{
    if (CLASS_OF(name) == rb_cString && rb_hash_lookup2(standard_tags, name, Qundef) == tag)
        return ST_CONTINUE;
    *(bool *)compatible = false;
    return ST_STOP;
}

bool parse_context_preserve_scanner(VALUE self)
{
    VALUE document = rb_ivar_get(self, id_document_body);
    return !NIL_P(document) && rb_ivar_get(document, id_preserve_scanner) == Qtrue;
}

VALUE parse_context_get_document_body(VALUE self)
{
    VALUE document = rb_ivar_get(self, id_document_body);
    if (NIL_P(document))
        rb_raise(rb_eRuntimeError, "Liquid::ParseContext#start_liquid_c_parsing has not yet been called");
    return document;
}

static VALUE parse_context_start_liquid_c_parsing(VALUE self)
{
    if (RB_UNLIKELY(!NIL_P(rb_ivar_get(self, id_document_body)))) {
        rb_raise(rb_eRuntimeError, "liquid-c parsing already started for this parse context");
    }
    VALUE document = document_body_new_instance();
    // User tags can read the shared scanner before parsing any of their own
    // markup. Keep Ruby parsing for this document when such tags are registered.
    VALUE environment = rb_ivar_get(self, id_environment);
    VALUE tags = rb_ivar_get(environment, id_tags);
    bool compatible = CLASS_OF(environment) == environment_class &&
        CLASS_OF(tags) == rb_cHash && RB_TYPE_P(standard_tags, T_HASH);
    if (compatible) rb_hash_foreach(tags, check_standard_tag, (VALUE)&compatible);
    if (!compatible) rb_ivar_set(document, id_preserve_scanner, Qtrue);
    rb_ivar_set(self, id_document_body, document);
    return Qnil;
}

static VALUE parse_context_cleanup_liquid_c_parsing(VALUE self)
{
    VALUE document = rb_ivar_get(self, id_document_body);
    if (!NIL_P(document)) document_body_finish(document);
    rb_ivar_set(self, id_document_body, Qnil);
    return Qnil;
}

void liquid_define_parse_context(void)
{
    id_document_body = rb_intern("document_body");
    id_environment = rb_intern("@environment");
    id_tags = rb_intern("@tags");
    id_preserve_scanner = rb_intern("@preserve_scanner");
    environment_class = rb_const_get(mLiquid, rb_intern("Environment"));
    VALUE tags = rb_const_get(mLiquid, rb_intern("Tags"));
    standard_tags = rb_const_get(tags, rb_intern("STANDARD_TAGS"));
    rb_global_variable(&environment_class);
    rb_global_variable(&standard_tags);

    VALUE cLiquidParseContext = rb_const_get(mLiquid, rb_intern("ParseContext"));
    rb_define_method(cLiquidParseContext, "start_liquid_c_parsing", parse_context_start_liquid_c_parsing, 0);
    rb_define_method(cLiquidParseContext, "cleanup_liquid_c_parsing", parse_context_cleanup_liquid_c_parsing, 0);
}
