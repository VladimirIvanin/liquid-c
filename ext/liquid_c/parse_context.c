#include "liquid.h"
#include "parse_context.h"
#include "document_body.h"
#include "stringutil.h"

static ID id_document_body, id_environment, id_tags, id_preserve_scanner;
static VALUE environment_class, standard_tags;

// A collision only selects the regular parser. Keep time linear in the
// registry and source sizes without allocating a Ruby String per tag.
enum { TAG_WORDS = 64 };
typedef struct {
    uint64_t bits[TAG_WORDS];
    bool any, unknown;
} custom_tags_t;

static size_t tag_slot(const char *name, size_t length)
{
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ (unsigned char)name[i]) * UINT32_C(16777619);
    return hash % (64 * TAG_WORDS);
}

static int collect_custom_tag(VALUE name, VALUE tag, VALUE opaque)
{
    custom_tags_t *custom = (void *)opaque;
    if (CLASS_OF(name) != rb_cString) {
        custom->unknown = true;
        return ST_STOP;
    }
    if (rb_hash_lookup2(standard_tags, name, Qundef) != tag) {
        size_t slot = tag_slot(RSTRING_PTR(name), (size_t)RSTRING_LEN(name));
        custom->bits[slot / 64] |= UINT64_C(1) << (slot % 64);
        custom->any = true;
    }
    return ST_CONTINUE;
}

// Only rule out tags. Inspect every opener, even in comments and raw text.
// A multiline liquid tag has its own grammar and can call any registered tag.
static bool may_call_custom_tag(VALUE source, const custom_tags_t *custom)
{
    const char *cursor = RSTRING_PTR(source), *end = cursor + RSTRING_LEN(source);
    while (cursor < end) {
        const char *open = memchr(cursor, '{', (size_t)(end - cursor));
        if (!open || end - open < 3) break;
        cursor = open + 1;
        if (*cursor != '%') continue;
        cursor++;
        if (*cursor == '-') cursor++;
        const char *start = read_while(cursor, end, rb_isspace);
        const char *stop = read_while(start, end, is_tag_id);
        if (stop == start) return true;
        size_t length = (size_t)(stop - start);
        if (length == 6 && !memcmp(start, "liquid", 6)) return true;
        size_t slot = tag_slot(start, length);
        if (custom->bits[slot / 64] & (UINT64_C(1) << (slot % 64))) return true;
        cursor = stop;
    }
    return false;
}

void parse_context_check_tags(VALUE self, VALUE document, VALUE source, bool liquid_tag)
{
    VALUE checked = rb_ivar_get(document, id_preserve_scanner);
    if (checked == Qtrue || (checked == source && !NIL_P(source))) return;
    bool preserve = !RB_TYPE_P(source, T_STRING) || liquid_tag;
    if (!preserve && memchr(RSTRING_PTR(source), '%', (size_t)RSTRING_LEN(source))) {
        VALUE environment = rb_ivar_get(self, id_environment);
        VALUE tags = rb_ivar_get(environment, id_tags);
        if (CLASS_OF(environment) == environment_class && CLASS_OF(tags) == rb_cHash && RB_TYPE_P(standard_tags, T_HASH)) {
            custom_tags_t custom = {0};
            rb_hash_foreach(tags, collect_custom_tag, (VALUE)&custom);
            preserve = custom.unknown || (custom.any && may_call_custom_tag(source, &custom)) ||
                !native_plain_tag_registry(tags);
        } else preserve = true;
    }
    // Remember which owned source was checked. A context may be reused
    // with a different tokenizer while a document is still being built.
    rb_ivar_set(document, id_preserve_scanner, preserve ? Qtrue : source);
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
    rb_ivar_set(self, id_document_body, document);
    return Qnil;
}

static VALUE parse_context_cleanup_liquid_c_parsing(VALUE self)
{
    VALUE document = rb_ivar_get(self, id_document_body);
    if (!NIL_P(document)) {
        if (!OBJ_FROZEN(document)) rb_ivar_set(document, id_preserve_scanner, Qnil);
        document_body_finish(document);
    }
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
