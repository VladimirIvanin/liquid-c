#include "liquid.h"
#include "mri_compat.h"
#include "parser.h"
#include "parse_context.h"
#include "document_body.h"
#include "variable.h"
#include <stdlib.h>
#ifdef HAVE_DLSYM
#include <dlfcn.h>
static VALUE (*native_hash_compare_by_id)(VALUE);
#endif

// This frontend is deliberately non-diagnostic. Unsupported syntax is returned
// to Liquid's parser, which owns mode-specific errors and warnings. All offsets
// refer to an owned, pinned string; no pointer survives an allocation.
typedef struct {
    VALUE source, cache, pending;
    VALUE markup, context, line;
    VALUE condition_literals, pending_value;
    bool literals_checked, guarded, compact_pending, tag_header;
    size_t initial_gc_count;
    size_t position, length, start, end;
    int token, operation;
    vm_assembler_t *code;
} native_parser_t;

enum { N_END = 256, N_ID, N_NUMBER, N_STRING, N_DOTDOT, N_COMPARE, N_UNSUPPORTED };
enum { N_SHORT_VARIABLE = 5 };

static ID id_name, id_lookups, id_commands, id_start, id_end;
static ID id_string_scanner, id_new_native, id_allocate_native, id_parser_loop;
static ID id_disabled_native, id_mode_native, id_cache_native;
static ID id_options_native, id_stats_native, id_enabled_native, id_parse_context_native, id_for_fields[6];
static VALUE native_context_class, native_case_class, native_if_class, native_unless_class, native_for_class;
static VALUE native_original_if, native_original_for;
static bool native_variable_ready;
static ID native_string_match, native_empty_array;
static VALUE native_const_class;
static int (*native_public_const_defined)(VALUE, ID);
static VALUE native_expression_class, native_parser_class, native_condition_class, native_literals, native_unbound_class;
static VALUE native_hash_readers[3];
enum { HASH_IDENTITY_READER, HASH_DEFAULT_PROC_READER, HASH_DEFAULT_READER };

static bool native_empty_filter_args_public(void)
{
    return native_public_const_defined && !NIL_P(native_const_class) &&
        native_public_const_defined(native_const_class, native_empty_array);
}

#ifndef HAVE_RB_AUTOLOAD_P
static VALUE native_autoload_reader = Qnil;
#endif

static VALUE native_autoload_p(VALUE owner, ID name)
{
#ifdef HAVE_RB_AUTOLOAD_P
    return rb_autoload_p(owner, name);
#else
    if (NIL_P(native_autoload_reader)) return Qtrue;
    VALUE args[] = { owner, ID2SYM(name), Qfalse };
    return liquid_method_call(3, args, native_autoload_reader);
#endif
}

// Stored builtin bodies read Hash metadata without invoking application
// overrides. Public Method APIs avoid depending on MRI's Hash layout.
static VALUE native_hash_property(VALUE hash, size_t reader)
{
    if (CLASS_OF(hash) != rb_cHash) return Qundef;
#ifdef HAVE_DLSYM
    if (reader == HASH_IDENTITY_READER && native_hash_compare_by_id) return native_hash_compare_by_id(hash);
#endif
    if (NIL_P(native_hash_readers[reader])) return Qundef;
    return liquid_method_call(1, &hash, native_hash_readers[reader]);
}

static bool native_normal_hash(VALUE hash)
{
    size_t before = liquid_gc_count();
    VALUE identity = native_hash_property(hash, HASH_IDENTITY_READER);
    return identity == Qfalse && liquid_gc_count() == before;
}

bool native_plain_tag_registry(VALUE tags)
{
    if (!native_normal_hash(tags)) return false;
    // UnboundMethod#bind_call allocates on MRI 3.2. Only dispatch directly
    // when both readers are builtins and tracing cannot run between them.
    ID proc = rb_intern("default_proc"), value = rb_intern("default");
    if (!variable_render_hooks_traced() && liquid_method_basic_definition_p(rb_cHash, proc) &&
        liquid_method_basic_definition_p(rb_cHash, value))
        return NIL_P(rb_funcallv(tags, proc, 0, NULL)) && NIL_P(rb_funcallv(tags, value, 0, NULL));
    return NIL_P(native_hash_property(tags, HASH_DEFAULT_PROC_READER)) &&
        NIL_P(native_hash_property(tags, HASH_DEFAULT_READER));
}

static VALUE native_capture_constant(VALUE owner, const char *name)
{
    ID id = rb_intern(name);
    if (!RB_TYPE_P(owner, T_CLASS) && !RB_TYPE_P(owner, T_MODULE)) return Qnil;
    if (!rb_const_defined_at(owner, id) || RTEST(native_autoload_p(owner, id))) return Qnil;
    return rb_const_get_at(owner, id);
}

typedef struct { const VALUE *owner; ID method; bool public_call; } primitive_guard_t;
static primitive_guard_t primitive_guards[96];
static size_t primitive_guard_count, short_primitive_guard_count;

static void native_guard_primitive(const VALUE *owner, const char *method)
{
    if (primitive_guard_count >= sizeof(primitive_guards) / sizeof(primitive_guards[0]))
        rb_raise(rb_eRuntimeError, "too many native primitive guards");
    primitive_guard_t *guard = &primitive_guards[primitive_guard_count++];
    guard->owner = owner;
    guard->method = rb_intern(method);
    guard->public_call = strcmp(method, "initialize_copy") && strcmp(method, "initialize_dup");
}

static bool native_primitives_standard(int operation)
{
    size_t count = operation == N_SHORT_VARIABLE ? short_primitive_guard_count : primitive_guard_count;
    for (size_t i = 0; i < count; i++) {
        const primitive_guard_t *guard = &primitive_guards[i];
        VALUE owner = *guard->owner;
        if (!liquid_method_basic_definition_p(owner, guard->method)) return false;
        if (guard->public_call && rb_method_boundp(owner, guard->method, 3) != 1) return false;
    }
    return true;
}

static VALUE native_public_method(VALUE self, VALUE receiver, VALUE name)
{
    return rb_method_boundp(CLASS_OF(receiver), SYM2ID(name), 3) == 1 ? Qtrue : Qfalse;
}

static bool native_snapshot_matches(VALUE value, VALUE snapshot)
{
    if (NIL_P(snapshot)) return true;
    if (!RB_TYPE_P(value, T_ARRAY) || !RB_TYPE_P(snapshot, T_ARRAY) || RARRAY_LEN(value) != RARRAY_LEN(snapshot)) return false;
    for (long i = 0; i < RARRAY_LEN(snapshot); i++)
        if (RARRAY_AREF(value, i) != RARRAY_AREF(snapshot, i)) return false;
    return true;
}

static bool native_constant_matches_at(VALUE owner, ID id, VALUE expected, VALUE snapshot)
{
    if (!rb_const_defined_at(owner, id) || RTEST(native_autoload_p(owner, id)) || rb_const_get_at(owner, id) != expected)
        return false;
    return native_snapshot_matches(expected, snapshot);
}

static VALUE native_constant_matches(VALUE self, VALUE owner, VALUE name, VALUE expected, VALUE snapshot)
{
    if (!RB_TYPE_P(owner, T_CLASS) && !RB_TYPE_P(owner, T_MODULE)) return Qfalse;
    Check_Type(name, T_SYMBOL);
    return native_constant_matches_at(owner, SYM2ID(name), expected, snapshot) ? Qtrue : Qfalse;
}

// Public reflection is portable but expensive. Amortize it only over complex
// expressions on Rubies which do not export the optional opaque method API.
static VALUE native_frontend_candidate(VALUE self, VALUE markup)
{
    if (!RB_TYPE_P(markup, T_STRING) || RSTRING_LEN(markup) < 1024) return Qfalse;
    const unsigned char *bytes = (const unsigned char *)RSTRING_PTR(markup);
    size_t count = 0;
    unsigned char quote = 0;
    for (long i = 0; i < RSTRING_LEN(markup); i++) {
        unsigned char c = bytes[i];
        if (quote) { if (c == quote) quote = 0; continue; }
        if (c == '\'' || c == '"') { quote = c; continue; }
        if (c == '.' || c == '[' || c == '|' || c == ',') {
            if (++count >= 128) return Qtrue;
        }
    }
    return Qfalse;
}


static bool native_conversion_is_standard(VALUE value)
{
    VALUE klass = CLASS_OF(value);
    if (!liquid_method_basic_definition_p(klass, rb_intern("respond_to?")) ||
        !liquid_method_basic_definition_p(klass, rb_intern("respond_to_missing?")) ||
        rb_method_boundp(klass, id_evaluate, 0)) return false;
    if (liquid_method_basic_definition_p(klass, rb_intern("to_i"))) return true;
    return false;
}

static bool native_space(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

static bool native_alpha(unsigned char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool native_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static void native_next(native_parser_t *p)
{
    const unsigned char *s = (const unsigned char *)RSTRING_PTR(p->source);
    size_t i = p->position, n = p->length;
    while (i < n && native_space(s[i])) i++;
    p->start = i;
    if (i == n) { p->token = N_END; p->end = i; return; }
    unsigned char c = s[i++];
    p->token = c;
    if (native_alpha(c)) {
        while (i < n && (native_alpha(s[i]) || native_digit(s[i]) || s[i] == '-')) i++;
        if (i < n && s[i] == '?') i++;
        p->token = N_ID;
    } else if (native_digit(c) || (c == '-' && i < n && native_digit(s[i]))) {
        while (i < n && native_digit(s[i])) i++;
        if (i + 1 < n && s[i] == '.' && native_digit(s[i + 1])) {
            i++;
            while (i < n && native_digit(s[i])) i++;
        }
        p->token = N_NUMBER;
    } else if (c == '\'' || c == '"') {
        while (i < n && s[i] != c) i++;
        if (i == n) p->token = N_UNSUPPORTED;
        else { i++; p->token = N_STRING; }
    } else if (c == '.' && i < n && s[i] == '.') {
        i++;
        p->token = N_DOTDOT;
    } else if (c == '<' || c == '>' || c == '=' || c == '!') {
        if (i < n && (s[i] == '=' || (c == '<' && s[i] == '>'))) {
            i++;
            p->token = N_COMPARE;
        } else p->token = c == '<' || c == '>' ? N_COMPARE : N_UNSUPPORTED;
    } else if (c != '.' && c != '[' && c != ']' && c != '(' && c != ')' &&
               c != '|' && c != ':' && c != ',') p->token = N_UNSUPPORTED;
    p->end = p->position = i;
}

static VALUE native_slice(native_parser_t *p, size_t start, size_t end)
{
    return rb_enc_str_new(RSTRING_PTR(p->source) + start, (long)(end - start), utf8_encoding);
}

static bool native_word_bytes(native_parser_t *p, const char *word, size_t length)
{
    return p->end - p->start == length && !memcmp(RSTRING_PTR(p->source) + p->start, word, length);
}

// Every keyword at these call sites is a string literal. Keep its length at
// the call site even when the compiler chooses not to inline the comparison.
#define native_word(parser, literal) native_word_bytes((parser), (literal), sizeof(literal) - 1)

static VALUE native_key(native_parser_t *p, size_t start, size_t end)
{
    if (p->guarded) {
        const char *source = RSTRING_PTR(p->source);
        while (end > start && native_space((unsigned char)source[end - 1])) end--;
        size_t position = start;
        while (position < end && !native_space((unsigned char)source[position])) position++;
        if (position == end) return native_slice(p, start, end);
    }
    VALUE key = rb_str_new(NULL, (long)(end - start));
    // Reserve once, then copy without allocating while a pointer is in use.
    char *out = RSTRING_PTR(key);
    const char *source = RSTRING_PTR(p->source);
    size_t written = 0;
    char quote = 0;
    for (size_t i = start; i < end; i++) {
        char c = source[i];
        if (quote || !native_space((unsigned char)c)) out[written++] = c;
        if (quote == c) quote = 0;
        else if (!quote && (c == '\'' || c == '"')) quote = c;
    }
    rb_str_set_len(key, (long)written);
    rb_enc_associate(key, utf8_encoding);
    return key;
}

// A finalizer can redefine a guarded method during allocation. Drop the pending
// parse before publishing cache entries or bytecode based on the old definition.
static bool native_gc_changed(const native_parser_t *p)
{
    return p->guarded && p->initial_gc_count != liquid_gc_count();
}

static VALUE native_pending_lookup(const native_parser_t *p, VALUE key)
{
    if (NIL_P(p->pending)) return Qundef;
    if (p->compact_pending && RB_TYPE_P(p->pending, T_STRING)) {
        if (RSTRING_LEN(key) == RSTRING_LEN(p->pending) &&
            !memcmp(RSTRING_PTR(key), RSTRING_PTR(p->pending), (size_t)RSTRING_LEN(key))) return p->pending_value;
        return Qundef;
    }
    return rb_hash_lookup2(p->pending, key, Qundef);
}

static VALUE native_cached(native_parser_t *p, size_t start, size_t end, VALUE value, VALUE cache_key)
{
    if (native_gc_changed(p)) return Qundef;
    rb_obj_freeze(value);
    if (NIL_P(p->cache)) return value;
    VALUE key = NIL_P(cache_key) ? native_key(p, start, end) : cache_key;
    if (native_gc_changed(p)) return Qundef;
    // The guarded compiler only reaches this point with a supplied key
    // after a miss. Its grammar has no nested cacheable expressions.
    if (!p->code || NIL_P(cache_key)) {
        VALUE previous = rb_hash_lookup2(p->cache, key, Qundef);
        if (previous != Qundef) return previous;
        previous = native_pending_lookup(p, key);
        if (previous != Qundef) return previous;
    }
    rb_obj_freeze(key);
    // Most fused outputs introduce one cache entry. Keep its key and value
    // on the parser stack; promote to a Hash for multiple distinct entries.
    if (p->compact_pending && NIL_P(p->pending)) {
        p->pending = key;
        p->pending_value = value;
        return value;
    }
    // The direct compiler commits only one insertion into the live cache.
    // Leave expressions requiring multiple new entries to the normal path.
    if (p->code) return Qundef;
    if (p->tag_header) return Qundef;
    if (NIL_P(p->pending) || (p->compact_pending && RB_TYPE_P(p->pending, T_STRING))) {
        VALUE previous_key = p->pending;
        p->pending = rb_hash_new();
        if (!NIL_P(previous_key)) {
            if (native_gc_changed(p)) return Qundef;
            rb_hash_aset(p->pending, previous_key, p->pending_value);
        }
        RB_GC_GUARD(previous_key);
    }
    if (native_gc_changed(p)) return Qundef;
    rb_hash_aset(p->pending, key, value);
    return value;
}

static VALUE native_object_alloc(VALUE klass)
{
    if (rb_get_alloc_func(klass) != rb_get_alloc_func(rb_cObject)) return Qundef;
    return rb_obj_alloc(klass);
}

// Cached expressions retain their identity and may have been edited by a tag.
// Only the ordinary, currently guarded expression classes can be inlined.
static bool native_compile_cached(vm_assembler_t *code, VALUE value, size_t gc)
{
    if (gc != liquid_gc_count()) return false;
    if (liquid_stack_check()) rb_raise(rb_eSysStackError, "stack level too deep");
    if (CLASS_OF(value) == cLiquidVariableLookup) {
        VALUE name = rb_ivar_get(value, id_name);
        VALUE lookups = rb_ivar_get(value, id_lookups);
        VALUE commands = rb_ivar_get(value, id_commands);
        if (CLASS_OF(name) != rb_cString || CLASS_OF(lookups) != rb_cArray || !RB_FIXNUM_P(commands) ||
            RARRAY_LEN(lookups) > 60 || RARRAY_LEN(lookups) > (long)(sizeof(unsigned long) * CHAR_BIT)) return false;
        vm_assembler_add_find_static_variable(code, name);
        size_t guards[60];
        long count = RARRAY_LEN(lookups);
        for (long i = 0; i < count; i++) {
            if (gc != liquid_gc_count()) return false;
            VALUE key = RARRAY_AREF(lookups, i);
            if (CLASS_OF(key) != rb_cString) return false;
            if (((unsigned long)FIX2LONG(commands) >> i) & 1) {
                vm_assembler_add_lookup_command(code, key);
            } else vm_assembler_add_lookup_const_key(code, key);
            if (i + 1 < count) guards[i] = vm_assembler_add_lookup_guard(code);
        }
        for (long i = 0; i + 1 < count; i++) vm_assembler_patch_lookup_guard(code, guards[i]);
        return true;
    }
    if (RB_SPECIAL_CONST_P(value) || CLASS_OF(value) == rb_cString) {
        // A cached literal with an evaluate/compile hook is observable too.
        if (!RB_SPECIAL_CONST_P(value) &&
            (!liquid_method_basic_definition_p(CLASS_OF(value), rb_intern("respond_to_missing?")) ||
             rb_method_boundp(CLASS_OF(value), id_evaluate, 0))) return false;
        vm_assembler_add_push_literal(code, value);
        return true;
    }
    return false;
}

static VALUE native_expression(native_parser_t *p);

static bool native_validate_expression(native_parser_t *p)
{
    if (liquid_stack_check()) {
        if (p->code || p->operation == N_SHORT_VARIABLE || p->tag_header) return false;
        rb_raise(rb_eSysStackError, "stack level too deep");
    }
    // The short parser also accepts small unsigned integers and quoted
    // lookup keys. Ranges, dynamic keys and other numbers use the Ruby path.
    bool short_variable = p->operation == N_SHORT_VARIABLE;
    bool short_integer = short_variable && !p->tag_header && p->token == N_NUMBER && p->end - p->start <= 9 &&
        native_digit(RSTRING_PTR(p->source)[p->start]) &&
        !memchr(RSTRING_PTR(p->source) + p->start, '.', p->end - p->start);
    if ((short_variable || p->tag_header) && p->token != N_ID && p->token != N_STRING &&
        !(p->tag_header && p->token == N_NUMBER) && !short_integer) return false;
    if (p->token == N_NUMBER || p->token == N_STRING) { native_next(p); return true; }
    if (p->token == '(') {
        native_next(p);
        if (!native_validate_expression(p) || p->token != N_DOTDOT) return false;
        native_next(p);
        if (!native_validate_expression(p) || p->token != ')') return false;
        native_next(p);
        return true;
    }
    if (p->token == N_ID) {
        if (native_word(p, "contains")) return false;
        native_next(p);
    } else if (p->token == '[') {
        native_next(p);
        if (!native_validate_expression(p) || p->token != ']') return false;
        native_next(p);
    } else return false;
    size_t lookups = 0;
    while (p->token == '.' || p->token == '[') {
        if (p->code && (++lookups > 60 || lookups > sizeof(unsigned long) * CHAR_BIT - 2)) return false;
        bool dot = p->token == '.';
        native_next(p);
        if (dot) {
            if (p->token != N_ID) return false;
        } else if (short_variable && !p->tag_header) {
            if (p->token != N_STRING) return false;
            // VariableParser scans brackets even inside a quoted key.
            const char *key = RSTRING_PTR(p->source) + p->start;
            size_t length = p->end - p->start;
            if (memchr(key, '[', length) || memchr(key, ']', length)) return false;
            native_next(p);
            if (p->token != ']') return false;
        } else if (short_variable || p->tag_header) {
            return false;
        } else if (!native_validate_expression(p) || p->token != ']') return false;
        native_next(p);
    }
    return true;
}

static bool native_validate_variable(native_parser_t *p, native_parser_t *name)
{
    native_next(p);
    if (p->token != N_END && !native_validate_expression(p)) return false;
    if (name) *name = *p;
    while (p->token == '|') {
        native_next(p);
        if (p->token != N_ID || native_word(p, "contains")) return false;
        native_next(p);
        if (p->token == ':') {
            if (p->tag_header) return false;
            native_next(p);
            while (true) {
                if (p->token == N_ID) {
                    native_parser_t saved = *p;
                    native_next(p);
                    if (p->token == ':') {
                        if (p->operation == N_SHORT_VARIABLE) return false;
                        native_next(p);
                    }
                    else *p = saved;
                }
                if (!native_validate_expression(p)) return false;
                if (p->token != ',') break;
                native_next(p);
            }
        }
    }
    return p->token == N_END;
}

static VALUE native_expression_probed(native_parser_t *p, const native_parser_t *validated, VALUE cache_key);

static VALUE native_expression(native_parser_t *p)
{
    return native_expression_probed(p, NULL, Qnil);
}

static VALUE native_expression_probed(native_parser_t *p, const native_parser_t *validated, VALUE cache_key)
{
    if (liquid_stack_check()) rb_raise(rb_eSysStackError, "stack level too deep");
    size_t start = p->start;
    if (!NIL_P(p->cache) && (p->token == N_ID || p->token == N_NUMBER || p->token == '(' || p->token == '[')) {
        bool literal = p->token == N_ID && (native_word(p, "nil") || native_word(p, "null") ||
            native_word(p, "true") || native_word(p, "false") || native_word(p, "blank") || native_word(p, "empty"));
        if (!literal) {
            native_parser_t probe = validated ? *validated : *p;
            if (validated || native_validate_expression(&probe)) {
                VALUE key = NIL_P(cache_key) ? native_key(p, start, probe.start) : cache_key;
                cache_key = key;
                if (native_gc_changed(p)) return Qundef;
                VALUE found = rb_hash_lookup2(p->cache, key, Qundef);
                if (found == Qundef) found = native_pending_lookup(p, key);
                if (found != Qundef) {
                    p->position = probe.position;
                    p->start = probe.start;
                    p->end = probe.end;
                    p->token = probe.token;
                    return found;
                }
            }
        }
    }
    if (p->token == N_STRING) {
        VALUE value = native_slice(p, start + 1, p->end - 1);
        native_next(p);
        return value;
    }
    if (p->token == N_NUMBER) {
        if (p->operation == N_SHORT_VARIABLE && !p->tag_header) {
            ID freeze = rb_intern("freeze");
            if (!liquid_method_basic_definition_p(rb_cInteger, freeze) || rb_method_boundp(rb_cInteger, freeze, 3) != 1)
                return Qundef;
        }
        VALUE text = native_slice(p, start, p->end);
        bool floating = memchr(RSTRING_PTR(text), '.', RSTRING_LEN(text)) != NULL;
        if (floating && RSTRING_LEN(text) > 64) return Qundef;
        if (!floating && !liquid_method_basic_definition_p(
            CLASS_OF(native_expression_class), rb_intern("Integer"))) return Qundef;
        VALUE value = floating ?
            DBL2NUM(liquid_str_to_dbl(text, 1)) : rb_str_to_inum(text, 10, 1);
        size_t end = p->end;
        native_next(p);
        value = native_cached(p, start, end, value, cache_key);
        if (value == Qundef) return Qundef;
        return value;
    }
    if (p->token == '(') {
        native_next(p);
        VALUE first = native_expression(p);
        if (first == Qundef || p->token != N_DOTDOT) return Qundef;
        native_next(p);
        VALUE last = native_expression(p);
        if (last == Qundef || p->token != ')') return Qundef;
        size_t end = p->end;
        native_next(p);
        VALUE range;
        if (rb_obj_is_kind_of(first, cLiquidVariableLookup) || rb_obj_is_kind_of(first, cLiquidRangeLookup) ||
            rb_obj_is_kind_of(last, cLiquidVariableLookup) || rb_obj_is_kind_of(last, cLiquidRangeLookup)) {
            if (!liquid_method_basic_definition_p(CLASS_OF(first), rb_intern("respond_to?")) ||
                !liquid_method_basic_definition_p(CLASS_OF(last), rb_intern("respond_to?"))) return Qundef;
            bool first_evaluates = rb_method_boundp(CLASS_OF(first), id_evaluate, 1);
            bool last_evaluates = rb_method_boundp(CLASS_OF(last), id_evaluate, 1);
            if (!first_evaluates && !last_evaluates) return Qundef;
            if (!first_evaluates && !liquid_method_basic_definition_p(CLASS_OF(first), rb_intern("respond_to_missing?"))) return Qundef;
            range = rb_obj_alloc(cLiquidRangeLookup);
            rb_ivar_set(range, id_start, first);
            rb_ivar_set(range, id_end, last);
        } else if ((RB_INTEGER_TYPE_P(first) || RB_TYPE_P(first, T_FLOAT) || RB_TYPE_P(first, T_STRING)) &&
                   (RB_INTEGER_TYPE_P(last) || RB_TYPE_P(last, T_FLOAT) || RB_TYPE_P(last, T_STRING))) {
            if (!native_conversion_is_standard(first) || !native_conversion_is_standard(last)) return Qundef;
            VALUE begin = RB_INTEGER_TYPE_P(first) ? first : (RB_TYPE_P(first, T_STRING) ?
                rb_str_to_inum(first, 10, 0) : rb_dbl2big(RFLOAT_VALUE(first)));
            VALUE end_value = RB_INTEGER_TYPE_P(last) ? last : (RB_TYPE_P(last, T_STRING) ?
                rb_str_to_inum(last, 10, 0) : rb_dbl2big(RFLOAT_VALUE(last)));
            range = rb_range_new(begin, end_value, false);
        } else return Qundef;
        range = native_cached(p, start, end, range, cache_key);
        return range;
    }
    VALUE name;
    bool literal = false;
    VALUE literal_value = Qnil;
    if (p->token == N_ID) {
        if (native_word(p, "contains")) return Qundef;
        if (native_word(p, "nil") || native_word(p, "null")) literal = true;
        else if (native_word(p, "true")) { literal = true; literal_value = Qtrue; }
        else if (native_word(p, "false")) { literal = true; literal_value = Qfalse; }
        else if (native_word(p, "blank") || native_word(p, "empty")) {
            literal = true;
            VALUE literals = native_literals;
            if (!RB_TYPE_P(literals, T_HASH)) return Qundef;
            literal_value = rb_hash_lookup2(literals, native_slice(p, start, p->end), Qundef);
            if (literal_value == Qundef) return Qundef;
        }
        name = native_slice(p, start, p->end);
        native_next(p);
        if (literal && p->token != '.' && p->token != '[') {
            return literal_value;
        }
    } else if (p->token == '[') {
        native_next(p);
        name = native_expression(p);
        if (name == Qundef || p->token != ']') return Qundef;
        native_next(p);
    } else return Qundef;

    VALUE lookups = rb_ary_new();
    VALUE commands = INT2FIX(0);
    while (p->token == '.' || p->token == '[') {
        bool command = p->token == '.';
        native_next(p);
        VALUE key;
        if (command) {
            if (p->token != N_ID) return Qundef;
            if (native_word(p, "size") || native_word(p, "first") || native_word(p, "last")) {
                size_t index = (size_t)RARRAY_LEN(lookups);
                VALUE bit = index < sizeof(unsigned long) * CHAR_BIT - 2 ? ULONG2NUM(1UL << index) :
                    liquid_big_lshift(rb_uint2big(1), SIZET2NUM(index));
                if (RB_FIXNUM_P(commands) && RB_FIXNUM_P(bit)) commands = LONG2FIX(FIX2LONG(commands) | FIX2LONG(bit));
                else commands = liquid_big_or(RB_FIXNUM_P(commands) ? rb_int2big(FIX2LONG(commands)) : commands, bit);
            }
            key = native_slice(p, p->start, p->end);
            native_next(p);
        } else {
            key = native_expression(p);
            if (key == Qundef || p->token != ']') return Qundef;
            native_next(p);
        }
        rb_ary_push(lookups, key);
    }
    VALUE value = rb_obj_alloc(cLiquidVariableLookup);
    rb_ivar_set(value, id_name, name);
    rb_ivar_set(value, id_lookups, lookups);
    rb_ivar_set(value, id_commands, commands);
    return native_cached(p, start, p->start, value, cache_key);
}

static bool native_comparison(native_parser_t *p)
{
    return p->token == N_COMPARE || (p->token == N_ID && native_word(p, "contains"));
}

static bool native_validate_comparison(native_parser_t *p)
{
    if (!native_validate_expression(p)) return false;
    if (native_comparison(p)) {
        native_next(p);
        if (!native_validate_expression(p)) return false;
    }
    return true;
}

static int native_cache_key(VALUE key, VALUE value, VALUE opaque)
{
    if (!RB_TYPE_P(key, T_STRING) || CLASS_OF(key) != rb_cString) {
        *(bool *)opaque = false;
        return ST_STOP;
    }
    return ST_CONTINUE;
}

static bool native_string_cache(VALUE cache)
{
    if (!native_normal_hash(cache)) return false;
    bool safe = true;
    rb_hash_foreach(cache, native_cache_key, (VALUE)&safe);
    return safe;
}

static VALUE native_condition_expression(native_parser_t *p)
{
    native_parser_t probe = *p;
    if (!native_validate_expression(&probe)) return Qundef;
    VALUE literals = p->condition_literals;
    if (!p->literals_checked) {
        VALUE condition = native_condition_class;
        if (!rb_cvar_defined(condition, rb_intern("@@method_literals"))) return Qundef;
        literals = rb_cvar_get(condition, rb_intern("@@method_literals"));
        if (!native_string_cache(literals) || !liquid_method_basic_definition_p(rb_cHash, rb_intern("[]"))) return Qundef;
        VALUE default_proc = native_hash_property(literals, HASH_DEFAULT_PROC_READER);
        VALUE default_value = native_hash_property(literals, HASH_DEFAULT_READER);
        if (!NIL_P(default_proc) || !NIL_P(default_value)) return Qundef;
        p->condition_literals = literals;
        p->literals_checked = true;
    }
    probe.condition_literals = p->condition_literals;
    probe.literals_checked = p->literals_checked;
    VALUE key = native_key(p, p->start, probe.start);
    if (liquid_gc_count() != p->initial_gc_count) return Qundef;
    VALUE literal = rb_hash_lookup2(literals, key, Qnil);
    if (RTEST(literal)) { *p = probe; return literal; }
    return native_expression_probed(p, &probe, key);
}

static VALUE native_condition_node(native_parser_t *p)
{
    VALUE left = native_condition_expression(p), right = Qnil, op = Qnil;
    if (left == Qundef) return Qundef;
    if (native_comparison(p)) {
        op = rb_str_to_interned_str(native_slice(p, p->start, p->end));
        native_next(p);
        right = native_condition_expression(p);
        if (right == Qundef) return Qundef;
    }
    VALUE node = native_object_alloc(native_condition_class);
    if (node == Qundef) return Qundef;
    rb_ivar_set(node, rb_intern("@left"), left);
    rb_ivar_set(node, rb_intern("@operator"), op);
    rb_ivar_set(node, rb_intern("@right"), right);
    rb_ivar_set(node, rb_intern("@child_relation"), Qnil);
    rb_ivar_set(node, rb_intern("@child_condition"), Qnil);
    return node;
}

static VALUE native_condition_body(native_parser_t *p)
{
    native_parser_t probe = *p;
    native_next(&probe);
    if (!native_validate_comparison(&probe)) return Qnil;
    while (probe.token == N_ID && (native_word(&probe, "and") || native_word(&probe, "or"))) {
        native_next(&probe);
        if (!native_validate_comparison(&probe)) return Qnil;
    }
    if (probe.token != N_END) return Qnil;
    if (!p->guarded) p->pending = rb_hash_new();
    native_next(p);
    VALUE root = native_condition_node(p), current = root;
    if (root == Qundef) return Qnil;
    while (p->token == N_ID && (native_word(p, "and") || native_word(p, "or"))) {
        VALUE relation = ID2SYM(rb_intern(native_word(p, "and") ? "and" : "or"));
        native_next(p);
        VALUE child = native_condition_node(p);
        if (child == Qundef) return Qnil;
        rb_ivar_set(current, rb_intern("@child_relation"), relation);
        rb_ivar_set(current, rb_intern("@child_condition"), child);
        current = child;
    }
    return rb_ary_new_from_args(2, root, p->pending);
}

static bool native_validate_for(native_parser_t *p)
{
    native_next(p);
    if (p->token != N_ID || native_word(p, "contains")) return false;
    native_next(p);
    if (p->token != N_ID || !native_word(p, "in")) return false;
    native_next(p);
    if (!native_validate_expression(p)) return false;
    if (p->token == N_ID && native_word(p, "reversed")) native_next(p);
    if (p->token != N_END && (!liquid_method_basic_definition_p(rb_cString, native_string_match) ||
        rb_method_boundp(rb_cString, native_string_match, 3) != 1)) return false;
    while (p->token == ',' || p->token == N_ID) {
        if (p->token == ',') native_next(p);
        if (p->token != N_ID || (!native_word(p, "offset") && !native_word(p, "limit"))) return false;
        native_next(p);
        if (p->token != ':') return false;
        native_next(p);
        if (!native_validate_expression(p)) return false;
    }
    return p->token == N_END;
}

static VALUE native_for_body(native_parser_t *p)
{
    native_parser_t probe = *p;
    if (!native_validate_for(&probe)) return Qnil;
    if (!p->guarded) p->pending = rb_hash_new();
    native_next(p);
    VALUE variable = native_slice(p, p->start, p->end);
    native_next(p); // in
    native_next(p);
    size_t start = p->start;
    VALUE collection = native_expression(p);
    if (collection == Qundef) return Qnil;
    VALUE markup = native_key(p, start, p->start);
    VALUE name = rb_str_dup(variable);
    rb_str_cat_cstr(name, "-");
    rb_str_append(name, markup);
    VALUE reversed = Qfalse, from = Qnil, limit = Qnil;
    if (p->token == N_ID && native_word(p, "reversed")) {
        reversed = native_slice(p, p->start, p->end);
        native_next(p);
    }
    while (p->token != N_END) {
        if (p->token == ',') native_next(p);
        bool offset = native_word(p, "offset");
        native_next(p); // colon
        native_next(p);
        VALUE value;
        probe = *p;
        bool continuation = offset && p->token == N_ID && native_word(p, "continue");
        native_next(&probe);
        if (continuation && probe.token != '.' && probe.token != '[') {
            value = ID2SYM(rb_intern("continue"));
            *p = probe;
        } else value = native_expression(p);
        if (value == Qundef) return Qnil;
        if (offset) from = value;
        else limit = value;
    }
    VALUE fields = rb_ary_new_from_args(6, variable, collection, name, reversed, from, limit);
    return rb_ary_new_from_args(2, fields, p->pending);
}

static VALUE native_single_expression_body(native_parser_t *p)
{
    native_parser_t probe = *p;
    native_next(&probe);
    if (!native_validate_expression(&probe) || probe.token != N_END) return Qnil;
    if (!p->guarded) p->pending = rb_hash_new();
    native_next(p);
    VALUE expression = native_expression(p);
    if (expression == Qundef) return Qnil;
    return rb_ary_new_from_args(2, expression, p->pending);
}

static bool native_validate_include(native_parser_t *p)
{
    native_next(p);
    if (!native_validate_expression(p)) return false;
    if (p->token == N_ID && (native_word(p, "with") || native_word(p, "for"))) {
        native_next(p);
        if (!native_validate_expression(p)) return false;
    }
    if (p->token == N_ID && native_word(p, "as")) {
        native_next(p);
        if (p->token != N_ID || native_word(p, "contains")) return false;
        native_next(p);
    }
    if (p->token == ',') native_next(p);
    while (p->token == N_ID && !native_word(p, "contains")) {
        native_next(p);
        if (p->token != ':') return false;
        native_next(p);
        if (!native_validate_expression(p)) return false;
        if (p->token == ',') native_next(p);
    }
    return p->token == N_END;
}

static VALUE native_include_body(native_parser_t *p)
{
    native_parser_t probe = *p;
    if (!native_validate_include(&probe)) return Qnil;
    native_next(p);
    VALUE template = native_expression(p);
    if (template == Qundef) return Qnil;
    VALUE variable = Qnil, alias = Qnil, is_for = Qfalse;
    bool has_variable = false;
    if (p->token == N_ID && (native_word(p, "with") || native_word(p, "for"))) {
        is_for = native_word(p, "for") ? Qtrue : Qfalse;
        has_variable = true;
        native_next(p);
        variable = native_expression(p);
        if (variable == Qundef) return Qnil;
    }
    if (p->token == N_ID && native_word(p, "as")) {
        native_next(p);
        alias = native_slice(p, p->start, p->end);
        native_next(p);
    }
    if (p->token == ',') native_next(p);
    VALUE attributes = rb_hash_new();
    while (p->token != N_END) {
        VALUE key = native_slice(p, p->start, p->end);
        native_next(p); // colon
        native_next(p);
        VALUE value = native_expression(p);
        if (value == Qundef || native_gc_changed(p)) return Qnil;
        rb_hash_aset(attributes, key, value);
        if (p->token == ',') native_next(p);
    }
    VALUE fields = rb_ary_new_from_args(6, template, variable, alias, is_for, attributes, has_variable ? Qtrue : Qfalse);
    return rb_ary_new_from_args(2, fields, p->pending);
}

#ifdef LIQUID_C_TEST_ALLOC_FAILURES
static VALUE native_parser_test_callback = Qnil;
static VALUE native_set_parser_test_callback(VALUE self, VALUE callback)
{
    if (!NIL_P(callback) && !rb_obj_is_proc(callback)) rb_raise(rb_eTypeError, "expected Proc or nil");
    native_parser_test_callback = callback;
    return callback;
}
#endif

static VALUE native_variable_body_probed(VALUE opaque, const native_parser_t *validated_name)
{
    native_parser_t *p = (void *)opaque;
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    if (!p->code && !NIL_P(native_parser_test_callback)) {
        VALUE callback = native_parser_test_callback;
        native_parser_test_callback = Qnil;
        rb_proc_call(callback, rb_ary_new());
        RB_GC_GUARD(callback);
    }
#endif
    if (p->operation == 1) return native_condition_body(p);
    if (p->operation == 2) return native_for_body(p);
    if (p->operation == 3) return native_single_expression_body(p);
    if (p->operation == 4) return native_include_body(p);
    if (!validated_name) {
        native_parser_t probe = *p;
        if (!native_validate_variable(&probe, NULL)) return Qnil;
    }
    if (!p->code && !p->compact_pending) p->pending = rb_hash_new();
    native_next(p);
    bool empty = p->token == N_END;
    VALUE name = empty ? Qnil : native_expression_probed(p, validated_name, Qnil);
    if (name == Qundef) return Qnil;
    if (p->code && !native_compile_cached(p->code, name, p->initial_gc_count)) return Qnil;
    VALUE filters = rb_ary_new();
    while (p->token == '|') {
        native_next(p);
        if (p->token != N_ID || native_word(p, "contains")) return Qnil;
        VALUE filter_name = native_slice(p, p->start, p->end);
        native_next(p);
        VALUE args = rb_ary_new(), kwargs = Qnil;
        if (p->token == ':') {
            native_next(p);
            while (true) {
                VALUE keyword = Qnil;
                if (p->token == N_ID) {
                    native_parser_t saved = *p;
                    native_next(p);
                    if (p->token == ':') {
                        if (p->code) return Qnil;
                        keyword = native_slice(p, saved.start, saved.end);
                        native_next(p);
                    }
                    else { *p = saved; keyword = Qnil; }
                }
                VALUE arg = native_expression(p);
                if (arg == Qundef) return Qnil;
                if (NIL_P(keyword)) {
                    if (p->code && !native_compile_cached(p->code, arg, p->initial_gc_count)) return Qnil;
                    rb_ary_push(args, arg);
                }
                else {
                    if (NIL_P(kwargs)) kwargs = rb_hash_new();
                    if (native_gc_changed(p)) return Qnil;
                    rb_hash_aset(kwargs, keyword, arg);
                }
                if (p->token != ',') break;
                native_next(p);
            }
        } else if (!native_empty_filter_args_public()) return Qnil;
        if (p->code) {
            long argc = RARRAY_LEN(args);
            if (argc > 254) return Qnil;
            vm_assembler_add_filter(p->code, rb_str_intern(filter_name), (size_t)argc);
        }
        VALUE filter = rb_ary_new_from_args(2, filter_name, args);
        if (!NIL_P(kwargs)) rb_ary_push(filter, kwargs);
        rb_ary_push(filters, filter);
    }
    if (p->token != N_END) return Qnil;
    if (p->code) return variable_from_parse(p->markup, p->context, p->line, name, filters);
    return rb_ary_new_from_args(3, name, filters, p->pending);
}

static VALUE native_variable_body(VALUE opaque)
{
    return native_variable_body_probed(opaque, NULL);
}

static bool native_payload_methods_standard(int operation)
{
    if (!native_primitives_standard(operation)) return false;
    VALUE constructors[] = { cLiquidVariableLookup, native_parser_class, cLiquidRangeLookup };
    size_t count = operation == N_SHORT_VARIABLE ? 2 : 3;
    for (size_t i = 0; i < count; i++) {
        VALUE owner = CLASS_OF(constructors[i]);
        if (!RB_TYPE_P(constructors[i], T_CLASS) ||
            rb_get_alloc_func(constructors[i]) != rb_get_alloc_func(rb_cObject) ||
            !liquid_method_basic_definition_p(owner, id_new_native) ||
            !liquid_method_basic_definition_p(owner, id_allocate_native)) return false;
    }
    if (operation == 1) {
        if (!RB_TYPE_P(native_condition_class, T_CLASS) ||
            rb_get_alloc_func(native_condition_class) != rb_get_alloc_func(rb_cObject)) return false;
        VALUE owner = CLASS_OF(native_condition_class);
        if (!liquid_method_basic_definition_p(owner, id_new_native) ||
            !liquid_method_basic_definition_p(owner, id_allocate_native)) return false;
    }
    if (operation != N_SHORT_VARIABLE) return true;
    // Parser#variable_lookups calls the inherited private Kernel#loop.
    // Flag 1 excludes private methods while still finding protected ones.
    return liquid_method_basic_definition_p(native_parser_class, id_parser_loop) &&
        rb_method_boundp(native_parser_class, id_parser_loop, 1) == 0;
}

static VALUE native_parse_payload(VALUE markup, VALUE cache, int operation, bool checked_cache, bool checked_methods, variable_compile_guard_t *guard)
{
    if (!RB_TYPE_P(markup, T_STRING) || CLASS_OF(markup) != rb_cString ||
        rb_enc_get_index(markup) != utf8_encoding_index) return Qnil;
    size_t before_gc = liquid_gc_count();
    if (!checked_methods && !native_payload_methods_standard(operation)) return Qnil;
    if (rb_enc_str_coderange(markup) == ENC_CODERANGE_BROKEN) return Qnil;
    if (!checked_methods && !NIL_P(cache) && (!RB_TYPE_P(cache, T_HASH) ||
        !liquid_method_basic_definition_p(CLASS_OF(cache), rb_intern("[]")) ||
        !liquid_method_basic_definition_p(CLASS_OF(cache), rb_intern("[]=")) ||
        !liquid_method_basic_definition_p(CLASS_OF(cache), rb_intern("key?")))) return Qnil;
    if (!NIL_P(cache) && !checked_cache && !native_string_cache(cache)) return Qnil;
    native_parser_t parser = { .cache = cache, .pending = Qnil, .operation = operation,
        .initial_gc_count = before_gc, .guarded = checked_methods };
    if (guard && guard->literals_checked) {
        parser.condition_literals = guard->condition_literals;
        parser.literals_checked = true;
    }
    parser.source = rb_str_dup_frozen(markup);
    if (rb_enc_get_index(parser.source) != utf8_encoding_index ||
        rb_enc_str_coderange(parser.source) == ENC_CODERANGE_BROKEN) return Qnil;
    parser.length = (size_t)RSTRING_LEN(parser.source);
    // The parser lives on the machine stack, so the conservative scan keeps its
    // VALUEs alive and pinned without a global root that could outlive an
    // abandoned fiber.
    VALUE result = native_variable_body((VALUE)&parser);
    if (!NIL_P(result) && !NIL_P(cache) && !native_normal_hash(cache)) result = Qnil;
    if ((!checked_cache || liquid_gc_count() != before_gc) && !native_payload_methods_standard(operation)) result = Qnil;
    RB_GC_GUARD(parser.source);
    if (guard && parser.literals_checked && liquid_gc_count() == before_gc) {
        guard->condition_literals = parser.condition_literals;
        guard->literals_checked = true;
    }
    RB_GC_GUARD(parser.pending);
    RB_GC_GUARD(cache);
    RB_GC_GUARD(result);
    return result;
}

static VALUE native_parse_variable(VALUE self, VALUE markup, VALUE cache) { return native_parse_payload(markup, cache, 0, false, false, NULL); }
static VALUE native_parse_condition(VALUE self, VALUE markup, VALUE cache) { return native_parse_payload(markup, cache, 1, false, false, NULL); }
static VALUE native_parse_for(VALUE self, VALUE markup, VALUE cache) { return native_parse_payload(markup, cache, 2, false, false, NULL); }
static VALUE native_parse_expression(VALUE self, VALUE markup, VALUE cache) { return native_parse_payload(markup, cache, 3, false, false, NULL); }

static int native_publish_entry(VALUE key, VALUE value, VALUE cache)
{
    if (liquid_method_basic_definition_p(CLASS_OF(cache), rb_intern("[]="))) rb_hash_aset(cache, key, value);
    else rb_funcall(cache, rb_intern("[]="), 2, key, value);
    return ST_CONTINUE;
}

static VALUE native_publish_cache(VALUE self, VALUE cache, VALUE pending)
{
    if (!RTEST(cache)) return Qnil;
    Check_Type(cache, T_HASH);
    if (NIL_P(pending)) return Qnil;
    Check_Type(pending, T_HASH);
    rb_hash_foreach(pending, native_publish_entry, cache);
    return Qnil;
}

static VALUE native_record_stats(VALUE self, VALUE context, VALUE reason)
{
    VALUE options = rb_ivar_get(context, id_options_native);
    if (!RB_TYPE_P(options, T_HASH)) return Qnil;
    VALUE stats = rb_hash_lookup2(options, ID2SYM(id_stats_native), Qnil);
    if (NIL_P(stats)) return Qnil;
    Check_Type(stats, T_HASH);
    VALUE count = rb_funcall(stats, rb_intern("fetch"), 2, reason, INT2FIX(0));
    count = rb_funcall(count, rb_intern("+"), 1, INT2FIX(1));
    rb_funcall(stats, rb_intern("[]="), 2, reason, count);
    return Qnil;
}

#ifdef LIQUID_HAVE_SHORT_VARIABLE_GUARDS
struct rb_method_entry_struct;
static const struct rb_method_entry_struct *(*short_method_entry)(VALUE, ID);
static const rb_event_flag_t *short_event_flags;
static const unsigned int *short_local_events;
static VALUE short_methods, short_constants, short_validator, short_scanner_class;
static VALUE output_methods, output_validator;
static ID short_document_id, short_cache_option, short_accepted, short_modes[3], output_stats_callbacks;
#define SHORT_METHOD_LIMIT 64
#define SHORT_CONSTANT_LIMIT 64
typedef struct {
    uintptr_t entries[SHORT_METHOD_LIMIT];
    struct { ID name; bool public_call; } specs[SHORT_METHOD_LIMIT];
    size_t gc;
    bool checked, valid;
} short_method_guards_t;
static short_method_guards_t short_method_guards, output_method_guards;
static ID short_constant_names[SHORT_CONSTANT_LIMIT];
static VALUE short_constant_reader;
static const unsigned long long *constant_invalidations;
static unsigned long long short_constant_epoch;
static bool short_constants_valid;
static long mutable_constant = -1;

enum { WARN_IF, WARN_FOR, WARN_ASSIGN, WARN_TAG_COUNT };
static struct {
    VALUE klass, methods, validator, constants;
    short_method_guards_t guard;
} warn_tags[WARN_TAG_COUNT];
static ID warn_tag_name, warn_tag_markup, warn_tag_blank, warn_tag_blocks;
static ID warn_tag_to, warn_tag_from, warn_tag_for_block, warn_tag_else_block, warn_tag_new_body, warn_tag_attach;
static VALUE warn_base_tag, warn_base_block;

#ifdef LIQUID_C_TEST_ALLOC_FAILURES
static size_t warn_tag_counts[WARN_TAG_COUNT];
static VALUE warn_tag_test_callback = Qnil;

static VALUE native_set_warn_tag_test_callback(VALUE self, VALUE callback)
{
    if (!NIL_P(callback) && !rb_obj_is_proc(callback)) rb_raise(rb_eTypeError, "expected Proc or nil");
    warn_tag_test_callback = callback;
    return callback;
}

static VALUE native_warn_tag_counts(VALUE self)
{
    return rb_ary_new_from_args(3, SIZET2NUM(warn_tag_counts[WARN_IF]), SIZET2NUM(warn_tag_counts[WARN_FOR]),
        SIZET2NUM(warn_tag_counts[WARN_ASSIGN]));
}
#endif

static bool short_variable_tracing(void)
{
    return *short_event_flags || *short_local_events;
}

static bool short_register_methods(VALUE methods, short_method_guards_t *guards)
{
    Check_Type(methods, T_ARRAY);
    if (RARRAY_LEN(methods) > SHORT_METHOD_LIMIT) return false;
    for (long i = 0; i < RARRAY_LEN(methods); i++) {
        VALUE spec = RARRAY_AREF(methods, i);
        Check_Type(spec, T_ARRAY);
        if (RARRAY_LEN(spec) != 3 || (!RB_TYPE_P(RARRAY_AREF(spec, 0), T_CLASS) &&
            !RB_TYPE_P(RARRAY_AREF(spec, 0), T_MODULE)) || !SYMBOL_P(RARRAY_AREF(spec, 1))) return false;
        guards->specs[i].name = SYM2ID(RARRAY_AREF(spec, 1));
        guards->specs[i].public_call = RTEST(RARRAY_AREF(spec, 2));
        rb_obj_freeze(spec);
    }
    return true;
}

static VALUE native_register_warn_tag(VALUE self, VALUE index, VALUE klass, VALUE methods, VALUE validator, VALUE constants)
{
    unsigned int kind = NUM2UINT(index);
    if (kind >= WARN_TAG_COUNT || RTEST(warn_tags[kind].klass) || !RB_TYPE_P(klass, T_CLASS) ||
        !rb_obj_is_proc(validator) || !short_register_methods(methods, &warn_tags[kind].guard)) return Qnil;
    Check_Type(constants, T_ARRAY);
    for (long i = 0; i < RARRAY_LEN(constants); i++) {
        VALUE spec = RARRAY_AREF(constants, i);
        Check_Type(spec, T_ARRAY);
        if (RARRAY_LEN(spec) != 4 || (!RB_TYPE_P(RARRAY_AREF(spec, 0), T_CLASS) &&
            !RB_TYPE_P(RARRAY_AREF(spec, 0), T_MODULE)) || !SYMBOL_P(RARRAY_AREF(spec, 1))) return Qnil;
        rb_obj_freeze(spec);
    }
    warn_tags[kind].methods = rb_obj_freeze(methods);
    warn_tags[kind].constants = rb_obj_freeze(constants);
    warn_tags[kind].validator = validator;
    warn_tags[kind].klass = klass;
    return Qnil;
}

static VALUE native_register_short_variable_guards(VALUE self, VALUE methods, VALUE constants, VALUE validator,
    VALUE scanner, VALUE compiler_methods, VALUE compiler_validator, VALUE reader)
{
    if (!NIL_P(short_methods)) return Qnil;
    Check_Type(constants, T_ARRAY);
    Check_Type(scanner, T_CLASS);
    if (!rb_obj_is_proc(validator)) rb_raise(rb_eTypeError, "expected guard validator Proc");
    if (RARRAY_LEN(constants) > SHORT_CONSTANT_LIMIT || !short_register_methods(methods, &short_method_guards)) return Qnil;
    for (long i = 0; i < RARRAY_LEN(constants); i++) {
        VALUE spec = RARRAY_AREF(constants, i);
        Check_Type(spec, T_ARRAY);
        if (RARRAY_LEN(spec) != 5 || (!RB_TYPE_P(RARRAY_AREF(spec, 0), T_CLASS) &&
            !RB_TYPE_P(RARRAY_AREF(spec, 0), T_MODULE)) || !SYMBOL_P(RARRAY_AREF(spec, 1))) return Qnil;
        if (!NIL_P(RARRAY_AREF(spec, 4))) {
            if (mutable_constant >= 0) reader = Qnil;
            mutable_constant = i;
        }
        short_constant_names[i] = SYM2ID(RARRAY_AREF(spec, 1));
        rb_obj_freeze(spec);
    }
    if (rb_obj_is_proc(reader)) {
        short_constant_reader = reader;
        constant_invalidations = dlsym(RTLD_DEFAULT, "ruby_vm_constant_cache_invalidations");
    }
    short_methods = rb_obj_freeze(methods);
    short_constants = rb_obj_freeze(constants);
    short_validator = validator;
    short_scanner_class = scanner;
#if defined(HAVE_RB_AUTOLOAD_P) && defined(HAVE_RB_GC_COUNT) && defined(HAVE_RB_METHOD_BASIC_DEFINITION_P)
    if (!NIL_P(compiler_methods) && rb_obj_is_proc(compiler_validator) &&
        short_register_methods(compiler_methods, &output_method_guards)) {
        output_methods = rb_obj_freeze(compiler_methods);
        output_validator = compiler_validator;
    }
#endif
    return Qnil;
}

static bool short_method_entries(VALUE methods, const short_method_guards_t *guards, uintptr_t *entries, bool capture)
{
    for (long i = 0; i < RARRAY_LEN(methods); i++) {
        VALUE spec = RARRAY_AREF(methods, i);
        VALUE owner = RARRAY_AREF(spec, 0);
        ID name = guards->specs[i].name;
        uintptr_t entry = (uintptr_t)short_method_entry(owner, name);
        if (!entry || (guards->specs[i].public_call && rb_method_boundp(owner, name, 3) != 1)) return false;
        if (capture) entries[i] = entry;
        else if (entries[i] != entry) return false;
    }
    return true;
}

static bool short_methods_standard(VALUE methods, VALUE validator, short_method_guards_t *guards, size_t gc)
{
    if (guards->checked && guards->gc == gc) {
        if (guards->valid) return short_method_entries(methods, guards, guards->entries, false);
        if (short_method_entries(methods, guards, guards->entries, false)) return false;
    }

    // Entries are opaque identity tokens, scoped to one GC epoch. Refresh
    // against the original Ruby methods before trusting a new set of tokens.
    // Keeping them as integers avoids rooting MRI's internal objects.
    uintptr_t entries[SHORT_METHOD_LIMIT];
    if (!liquid_method_basic_definition_p(native_unbound_class, rb_intern("bind_call")) ||
        !liquid_method_basic_definition_p(native_unbound_class, rb_intern("==")) ||
        !short_method_entries(methods, guards, entries, true)) return false;
    bool valid = RTEST(rb_proc_call_with_block(validator, 0, NULL, Qnil));
    if (gc != liquid_gc_count() || short_variable_tracing() ||
        !liquid_method_basic_definition_p(native_unbound_class, rb_intern("bind_call")) ||
        !liquid_method_basic_definition_p(native_unbound_class, rb_intern("==")) ||
        !short_method_entries(methods, guards, entries, false)) return false;
    memcpy(guards->entries, entries, (size_t)RARRAY_LEN(methods) * sizeof(*entries));
    guards->gc = gc;
    // A patched parser is often permanent. Remember negative validation
    // as well, but retry when any entry changes or GC invalidates the tokens.
    guards->valid = valid;
    guards->checked = true;
    return valid;
}

static bool short_constants_standard(void)
{
    // Only the bindings are covered by MRI's counter. In-place changes
    // to the lexer table must always be detected.
    unsigned long long epoch = constant_invalidations ? *constant_invalidations : 0;
    if (constant_invalidations && short_constants_valid && epoch == short_constant_epoch) {
        if (mutable_constant < 0) return true;
        VALUE spec = RARRAY_AREF(short_constants, mutable_constant);
        return native_snapshot_matches(RARRAY_AREF(spec, 2), RARRAY_AREF(spec, 4));
    }
    for (long i = 0; i < RARRAY_LEN(short_constants); i++) {
        VALUE spec = RARRAY_AREF(short_constants, i);
        VALUE owner = RARRAY_AREF(spec, 0);
        ID name = short_constant_names[i];
        if (RARRAY_AREF(spec, 3) == Qfalse) {
            if (rb_const_defined_at(owner, name)) return false;
        } else if (!native_constant_matches_at(owner, name, RARRAY_AREF(spec, 2), RARRAY_AREF(spec, 4))) {
            return false;
        }
    }
    if (constant_invalidations) {
        if (*constant_invalidations != epoch) return false;
        short_constant_epoch = epoch;
        short_constants_valid = true;
    }
    return true;
}

enum { SHORT_CACHE_LIMIT = 32, OUTPUT_SCAN_STEP = 1024, OUTPUT_SCAN_LIMIT = 16384 };

static VALUE short_expression_cache(VALUE context, bool allow_explicit_cache, variable_compile_guard_t *output)
{
    if (!RTEST(rb_ivar_get(context, short_document_id)) ||
        parse_context_preserve_scanner(context) ||
        rb_ivar_get(context, id_disabled_native) != Qfalse || !RTEST(rb_ivar_get(mLiquidC, id_enabled_native)))
        return Qundef;
    const char *optout = getenv("LIQUID_C_NATIVE_PARSER");
    if (optout && !strcmp(optout, "false")) return Qundef;
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    if (!NIL_P(native_parser_test_callback)) return Qundef;
#endif
    VALUE mode = rb_ivar_get(context, id_mode_native);
    if (mode != ID2SYM(short_modes[0]) && mode != ID2SYM(short_modes[1]) && mode != ID2SYM(short_modes[2]))
        return Qundef;
    VALUE scanner = rb_ivar_get(context, id_string_scanner);
    if (CLASS_OF(scanner) != short_scanner_class || OBJ_FROZEN(scanner) ||
        !liquid_method_basic_definition_p(short_scanner_class, rb_intern("is_a?"))) return Qundef;
    VALUE options = rb_ivar_get(context, id_options_native);
    if (CLASS_OF(options) != rb_cHash ||
        (!allow_explicit_cache && RTEST(rb_hash_lookup2(options, ID2SYM(short_cache_option), Qnil))))
        return Qundef;
    VALUE cache = rb_ivar_get(context, id_cache_native);
    if (!RTEST(cache)) return Qnil;
    if (CLASS_OF(cache) != rb_cHash || OBJ_FROZEN(cache)) return Qundef;
    size_t size = RHASH_SIZE(cache);
    if (!output) return size <= SHORT_CACHE_LIMIT ? cache : Qundef;

    // A successful scan covers a run of outputs until Ruby or GC intervenes.
    // For large caches, use the normal parser until enough outputs have
    // accumulated to pay for one full scan. Never infer validity from size.
    if (output->cache_scan_budget < OUTPUT_SCAN_LIMIT) output->cache_scan_budget += OUTPUT_SCAN_STEP;
    if (size > output->cache_scan_budget) return Qundef;
    output->cache_scan_budget = 0;
    return cache;
}

static VALUE native_short_variable(VALUE markup, VALUE context, VALUE variable)
{
    if (NIL_P(short_methods) || !RB_TYPE_P(markup, T_STRING) || CLASS_OF(markup) != rb_cString) return Qnil;
    size_t length = (size_t)RSTRING_LEN(markup);
    if (length > 256) return Qnil;
    // Simple names are cheaper in the regular parser than checking short-path guards.
    const char *bytes = RSTRING_PTR(markup);
    if (!memchr(bytes, '.', length) && !memchr(bytes, '|', length)) return Qnil;
    if (short_variable_tracing() || CLASS_OF(context) != native_context_class ||
        CLASS_OF(variable) != cLiquidVariable || rb_enc_get_index(markup) != utf8_encoding_index) return Qnil;
    VALUE cache = short_expression_cache(context, false, NULL);
    if (cache == Qundef) return Qnil;

    native_parser_t probe = {
        .source = markup, .length = length, .operation = N_SHORT_VARIABLE,
    };
    native_parser_t name_end;
    if (!native_validate_variable(&probe, &name_end)) return Qnil;

    size_t gc = liquid_gc_count();
    bool refresh = !short_method_guards.valid || short_method_guards.gc != gc;
    if (!liquid_method_basic_definition_p(rb_cArray, rb_intern("all?")) ||
        !short_methods_standard(short_methods, short_validator, &short_method_guards, gc) ||
        !native_payload_methods_standard(N_SHORT_VARIABLE) || !short_constants_standard() ||
        gc != liquid_gc_count() || short_variable_tracing()) return Qnil;
    // Refresh can run Ruby. Read the cache and other inputs after it returns.
    if (refresh) {
        cache = short_expression_cache(context, false, NULL);
        if (cache == Qundef) return Qnil;
    }
    if (!NIL_P(cache) && !native_string_cache(cache)) return Qnil;

    native_parser_t parser = {
        .source = rb_str_dup_frozen(markup), .cache = cache, .pending = Qnil, .operation = N_SHORT_VARIABLE,
        .initial_gc_count = gc, .guarded = true, .compact_pending = true,
    };
    if (gc != liquid_gc_count() || rb_enc_get_index(parser.source) != utf8_encoding_index ||
        rb_enc_str_coderange(parser.source) == ENC_CODERANGE_BROKEN) return Qnil;
    parser.length = (size_t)RSTRING_LEN(parser.source);
    // Guard refresh can yield to Ruby. In that case validate the owned copy.
    const native_parser_t *validated_name = refresh ? NULL : &name_end;
    VALUE result = native_variable_body_probed((VALUE)&parser, validated_name);
    RB_GC_GUARD(parser.source);
    if (NIL_P(result) || gc != liquid_gc_count() || short_variable_tracing()) return Qnil;
    VALUE pending = rb_ary_pop(result);
    if (RB_TYPE_P(pending, T_STRING)) rb_hash_aset(cache, pending, parser.pending_value);
    else native_publish_cache(Qnil, cache, pending);
    native_record_stats(Qnil, context, ID2SYM(short_accepted));
    RB_GC_GUARD(result);
    return result;
}

static bool warn_tag_constants_standard(unsigned int kind)
{
    VALUE constants = warn_tags[kind].constants;
    for (long i = 0; i < RARRAY_LEN(constants); i++) {
        VALUE spec = RARRAY_AREF(constants, i);
        VALUE owner = RARRAY_AREF(spec, 0);
        ID name = SYM2ID(RARRAY_AREF(spec, 1));
        VALUE presence = RARRAY_AREF(spec, 3);
        if (presence == Qtrue) {
            if (!native_constant_matches_at(owner, name, RARRAY_AREF(spec, 2), Qnil)) return false;
        } else if (presence == Qnil ? rb_const_defined_from(owner, name) : rb_const_defined_at(owner, name)) return false;
    }
    return true;
}

static bool warn_tag_guard(unsigned int kind, size_t gc)
{
    short_method_guards_t *tag_guard = &warn_tags[kind].guard;
    VALUE methods = warn_tags[kind].methods;
    VALUE super = rb_class_get_superclass(warn_tags[kind].klass);
    // The initialize methods use super. Check the actual chain, including
    // MRI's internal classes for modules inserted between these owners.
    if (kind == WARN_ASSIGN ? super != warn_base_tag :
        super != warn_base_block || rb_class_get_superclass(super) != warn_base_tag) return false;
    bool refresh = !short_method_guards.valid || short_method_guards.gc != gc;
    if (!liquid_method_basic_definition_p(rb_cArray, rb_intern("all?")) ||
        !short_methods_standard(methods, warn_tags[kind].validator, tag_guard, gc) ||
        !liquid_method_basic_definition_p(rb_cArray, rb_intern("all?")) ||
        !short_methods_standard(short_methods, short_validator, &short_method_guards, gc) ||
        (refresh && !short_method_entries(methods, tag_guard, tag_guard->entries, false)) ||
        !short_constants_standard() || !warn_tag_constants_standard(kind) ||
        !native_payload_methods_standard(N_SHORT_VARIABLE)) return false;

    ID to_f = rb_intern("to_f"), freeze = rb_intern("freeze");
    if (!liquid_method_basic_definition_p(rb_cString, to_f) || rb_method_boundp(rb_cString, to_f, 3) != 1 ||
        !liquid_method_basic_definition_p(rb_cInteger, freeze) || rb_method_boundp(rb_cInteger, freeze, 3) != 1 ||
        !liquid_method_basic_definition_p(rb_cFloat, freeze) || rb_method_boundp(rb_cFloat, freeze, 3) != 1) return false;
    if (kind == WARN_IF)
        return liquid_method_basic_definition_p(rb_cArray, rb_intern("push")) &&
            rb_method_boundp(rb_cArray, rb_intern("push"), 3) == 1 &&
            liquid_method_basic_definition_p(native_condition_class, rb_intern("send")) &&
            rb_method_boundp(native_condition_class, rb_intern("send"), 3) == 1;
    if (kind == WARN_ASSIGN)
        return native_empty_filter_args_public() &&
            rb_get_alloc_func(cLiquidVariable) == rb_get_alloc_func(rb_cObject) &&
            liquid_method_basic_definition_p(rb_cString, rb_intern("=~")) &&
            liquid_method_basic_definition_p(CLASS_OF(rb_cRegexp), rb_intern("last_match")) &&
            rb_method_boundp(CLASS_OF(rb_cRegexp), rb_intern("last_match"), 3) == 1;
    return true;
}

static int warn_tag_option(VALUE key, VALUE value, VALUE opaque)
{
    if (!SYMBOL_P(key) || (key == ID2SYM(id_stats_native) && RTEST(value))) {
        *(bool *)opaque = false;
        return ST_STOP;
    }
    return ST_CONTINUE;
}

static VALUE warn_tag_cache(VALUE context)
{
    const char *optout = getenv("LIQUID_C_NATIVE_TAGS");
    if (optout && !strcmp(optout, "false")) return Qundef;
    if (rb_ivar_get(context, id_mode_native) != ID2SYM(short_modes[1])) return Qundef;
    VALUE cache = short_expression_cache(context, true, NULL);
    if (cache == Qundef) return Qundef;
    // Keep callbacks and the public variable statistics on their usual path.
    bool standard = true;
    rb_hash_foreach(rb_ivar_get(context, id_options_native), warn_tag_option, (VALUE)&standard);
    if (!standard) return Qundef;
    return cache;
}

static VALUE warn_assign_target(native_parser_t *parser, VALUE *rhs)
{
    native_next(parser);
    if (parser->token != N_ID || native_word(parser, "contains")) return Qundef;
    size_t position = parser->end;
    const char *bytes = RSTRING_PTR(parser->source);
    if (bytes[position - 1] == '?') return Qundef;
    while (position < parser->length && native_space((unsigned char)bytes[position])) position++;
    if (position == parser->length || bytes[position++] != '=') return Qundef;
    while (position < parser->length && native_space((unsigned char)bytes[position])) position++;
    VALUE target = native_slice(parser, parser->start, parser->end);
    *rhs = native_slice(parser, position, parser->length);
    return target;
}

// Only construct the header here. Tag#parse still owns the body, depth,
// whitespace and alternate branches, including all their Ruby dispatch.
static VALUE warn_tag_header(VALUE klass, VALUE name, VALUE markup, VALUE context)
{
    unsigned int kind = 0;
    while (kind < WARN_TAG_COUNT && klass != warn_tags[kind].klass) kind++;
    if (kind == WARN_TAG_COUNT || NIL_P(short_methods) || short_variable_tracing() ||
        CLASS_OF(context) != native_context_class || RSTRING_LEN(markup) > 256) return Qundef;
    VALUE cache = warn_tag_cache(context);
    if (cache == Qundef) return Qundef;
    size_t gc = liquid_gc_count();
    // Only a method snapshot refresh calls the Ruby validators. Re-read
    // the options and cache after either validator could have run.
    bool refresh = !short_method_guards.valid || short_method_guards.gc != gc ||
        !warn_tags[kind].guard.valid || warn_tags[kind].guard.gc != gc;
    if (!warn_tag_guard(kind, gc) || (refresh && warn_tag_cache(context) != cache) ||
        (!NIL_P(cache) && !native_string_cache(cache)) || gc != liquid_gc_count() || short_variable_tracing()) return Qundef;

    native_parser_t parser = {
        .source = rb_str_dup_frozen(markup), .cache = cache, .pending = Qnil,
        .initial_gc_count = gc, .guarded = true, .compact_pending = true, .tag_header = true,
        .operation = kind == WARN_ASSIGN ? N_SHORT_VARIABLE : kind == WARN_IF ? 1 : 2,
    };
    if (rb_enc_str_coderange(parser.source) == ENC_CODERANGE_BROKEN) return Qundef;
    parser.length = (size_t)RSTRING_LEN(parser.source);
    VALUE target = Qnil, rhs = Qnil;
    if (kind == WARN_ASSIGN) {
        target = warn_assign_target(&parser, &rhs);
        if (target == Qundef) return Qundef;
        parser.source = rb_str_dup_frozen(rhs);
        parser.length = (size_t)RSTRING_LEN(rhs);
        parser.position = 0;
    }
    if (native_gc_changed(&parser)) return Qundef;
    VALUE header = native_variable_body((VALUE)&parser);
    if (NIL_P(header) || native_gc_changed(&parser)) return Qundef;
    VALUE payload = RARRAY_AREF(header, 0);
    VALUE line = rb_ivar_get(context, id_ivar_line_number);
    VALUE tag = native_object_alloc(klass);
    if (tag == Qundef || native_gc_changed(&parser)) return Qundef;
    rb_ivar_set(tag, warn_tag_name, name);
    rb_ivar_set(tag, warn_tag_markup, markup);
    rb_ivar_set(tag, id_parse_context_native, context);
    rb_ivar_set(tag, id_ivar_line_number, line);
    if (kind == WARN_ASSIGN) {
        VALUE variable = variable_from_parse(rhs, context, line, payload, RARRAY_AREF(header, 1));
        rb_ivar_set(tag, warn_tag_to, target);
        rb_ivar_set(tag, warn_tag_from, variable);
    } else {
        rb_ivar_set(tag, warn_tag_blank, Qtrue);
        if (kind == WARN_IF) rb_ivar_set(tag, warn_tag_blocks, rb_ary_new_from_args(1, payload));
        else {
            rb_ivar_set(tag, id_for_fields[5], RARRAY_AREF(payload, 5)); // @limit
            rb_ivar_set(tag, id_for_fields[4], RARRAY_AREF(payload, 4)); // @from
            for (size_t i = 0; i < 4; i++) rb_ivar_set(tag, id_for_fields[i], RARRAY_AREF(payload, i));
        }
    }
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    if (!NIL_P(warn_tag_test_callback)) {
        VALUE callback = warn_tag_test_callback;
        warn_tag_test_callback = Qnil;
        rb_proc_call_with_block(callback, 0, NULL, Qnil);
        RB_GC_GUARD(callback);
        return Qundef;
    }
#endif
    if (native_gc_changed(&parser) || short_variable_tracing()) return Qundef;

    // Publish at most one new key, with the original cache and expression object.
    if (!NIL_P(parser.pending)) rb_hash_aset(cache, parser.pending, parser.pending_value);
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    warn_tag_counts[kind]++;
#endif
    if (kind == WARN_IF) {
        VALUE body = rb_funcall(tag, warn_tag_new_body, 0);
        rb_funcallv_public(payload, warn_tag_attach, 1, &body);
    } else if (kind == WARN_FOR) {
        rb_ivar_set(tag, warn_tag_for_block, rb_funcall(tag, warn_tag_new_body, 0));
        rb_ivar_set(tag, warn_tag_else_block, Qnil);
    }
    RB_GC_GUARD(header);
    RB_GC_GUARD(parser.source);
    return tag;
}

static int native_output_option(VALUE key, VALUE value, VALUE opaque)
{
    bool *standard = (bool *)opaque;
    if (!SYMBOL_P(key) || (!NIL_P(value) &&
        (key == ID2SYM(id_stats_native) || key == ID2SYM(output_stats_callbacks) ||
         key == ID2SYM(short_cache_option)))) {
        *standard = false;
        return ST_STOP;
    }
    return ST_CONTINUE;
}

static bool native_output_primitives_standard(void)
{
    return liquid_method_basic_definition_p(rb_cRegexp, rb_intern("match?")) &&
        rb_method_boundp(rb_cRegexp, rb_intern("match?"), 3) == 1 &&
        liquid_method_basic_definition_p(rb_cArray, rb_intern("size")) &&
        rb_method_boundp(rb_cArray, rb_intern("size"), 3) == 1 &&
        liquid_method_basic_definition_p(rb_cInteger, rb_intern("[]")) &&
        rb_method_boundp(rb_cInteger, rb_intern("[]"), 3) == 1 &&
        liquid_method_basic_definition_p(rb_cInteger, rb_intern("<=")) &&
        rb_method_boundp(rb_cInteger, rb_intern("<="), 3) == 1 &&
        liquid_method_basic_definition_p(rb_cString, rb_intern("respond_to?"));
}

static bool native_output_guard(variable_parse_args_t *args, size_t gc)
{
    variable_compile_guard_t *guard = args->guard;
    if (guard->valid && guard->gc_count == gc) return true;
    guard->valid = false;
    if (CLASS_OF(args->parse_context) != native_context_class) return false;
    bool refresh_short = !short_method_guards.valid || short_method_guards.gc != gc;
    if (!liquid_method_basic_definition_p(rb_cArray, rb_intern("all?")) ||
        !short_methods_standard(output_methods, output_validator, &output_method_guards, gc) ||
        !liquid_method_basic_definition_p(rb_cArray, rb_intern("all?")) ||
        !short_methods_standard(short_methods, short_validator, &short_method_guards, gc) ||
        (refresh_short && !short_method_entries(output_methods, &output_method_guards, output_method_guards.entries, false)) ||
        !native_payload_methods_standard(N_SHORT_VARIABLE) || !native_output_primitives_standard() || !short_constants_standard() ||
        rb_get_alloc_func(cLiquidVariable) != rb_get_alloc_func(rb_cObject) ||
        gc != liquid_gc_count() || short_variable_tracing()) return false;
    VALUE options = rb_ivar_get(args->parse_context, id_options_native);
    if (CLASS_OF(options) != rb_cHash) return false;
    bool standard = true;
    rb_hash_foreach(options, native_output_option, (VALUE)&standard);
    if (!standard) return false;
    // native_output_option already rejected explicit caches.
    VALUE cache = short_expression_cache(args->parse_context, true, guard);
    if (cache == Qundef || (!NIL_P(cache) && !native_string_cache(cache))) return false;
    guard->cache = cache;
    guard->gc_count = gc;
    guard->valid = true;
    return true;
}

static void native_restore_output(vm_assembler_t *code, const vm_assembler_t *saved, size_t instruction_size, size_t unique_index)
{
    size_t count = c_buffer_size(&code->constants) / sizeof(VALUE);
    for (size_t i = unique_index + 1; i < count; i++) {
        st_data_t key = ((VALUE *)code->constants.data)[i];
        st_delete(code->constants_table, &key, NULL);
    }
    code->instructions.data_end = code->instructions.data + instruction_size;
    if (code->constants.data)
        code->constants.data_end = code->constants.data + unique_index * sizeof(VALUE);
    code->stack_size = saved->stack_size;
    code->max_stack_size = saved->max_stack_size;
    code->protected_stack_size = saved->protected_stack_size;
}

#ifdef LIQUID_C_TEST_ALLOC_FAILURES
static size_t native_compiled_outputs;

static VALUE native_compiled_output_count(VALUE self)
{
    return SIZET2NUM(native_compiled_outputs);
}
#endif

// Keep the lexed spans for the common one-dot expression and its short
// filter chain. The general frontend handles longer or different shapes.
typedef struct { size_t start, end; } native_span_t;
typedef struct {
    native_span_t head, lookup;
    struct { native_span_t name, argument; } filters[4];
    size_t count;
    bool command;
} native_short_output_t;

static bool native_short_output(native_parser_t parser, native_short_output_t *output)
{
    native_next(&parser);
    if (parser.token != N_ID || native_word(&parser, "contains")) return false;
    output->head = (native_span_t){ parser.start, parser.end };
    native_next(&parser);
    if (parser.token != '.') return false;
    native_next(&parser);
    if (parser.token != N_ID) return false;
    output->lookup = (native_span_t){ parser.start, parser.end };
    output->command = native_word(&parser, "size") || native_word(&parser, "first") || native_word(&parser, "last");
    native_next(&parser);
    while (parser.token == '|' && output->count < 4) {
        size_t index = output->count++;
        native_next(&parser);
        if (parser.token != N_ID || native_word(&parser, "contains")) return false;
        output->filters[index].name = (native_span_t){ parser.start, parser.end };
        native_next(&parser);
        if (parser.token == ':') {
            native_next(&parser);
            if (parser.token != N_STRING) return false;
            output->filters[index].argument = (native_span_t){ parser.start + 1, parser.end - 1 };
            native_next(&parser);
        } else if (!native_empty_filter_args_public()) return false;
    }
    return parser.token == N_END;
}

static VALUE native_emit_short_output(native_parser_t *parser, const native_short_output_t *output)
{
    vm_assembler_t *code = parser->code;
    VALUE cache_key = Qnil;
    VALUE value = Qundef;
    if (!NIL_P(parser->cache)) {
        cache_key = native_key(parser, output->head.start, output->lookup.end);
        if (native_gc_changed(parser)) return Qnil;
        value = rb_hash_lookup2(parser->cache, cache_key, Qundef);
    }
    if (value == Qundef) {
        VALUE name = native_slice(parser, output->head.start, output->head.end);
        VALUE key = native_slice(parser, output->lookup.start, output->lookup.end);
        VALUE lookups = rb_ary_new_from_args(1, key);
        value = rb_obj_alloc(cLiquidVariableLookup);
        rb_ivar_set(value, id_name, name);
        rb_ivar_set(value, id_lookups, lookups);
        rb_ivar_set(value, id_commands, INT2FIX(output->command));
        value = native_cached(parser, output->head.start, output->lookup.end, value, cache_key);
        if (value == Qundef) return Qnil;
        vm_assembler_add_find_static_variable(code, name);
        if (output->command) vm_assembler_add_lookup_command(code, key);
        else vm_assembler_add_lookup_const_key(code, key);
    } else if (!native_compile_cached(code, value, parser->initial_gc_count)) {
        return Qnil;
    }
    VALUE filters = rb_ary_new_capa((long)output->count);
    for (size_t i = 0; i < output->count; i++) {
        native_span_t name = output->filters[i].name;
        native_span_t argument = output->filters[i].argument;
        VALUE filter = native_slice(parser, name.start, name.end);
        VALUE args;
        if (argument.start) {
            VALUE arg = native_slice(parser, argument.start, argument.end);
            if (!native_compile_cached(code, arg, parser->initial_gc_count)) return Qnil;
            args = rb_ary_new_from_args(1, arg);
        } else {
            args = rb_ary_new();
        }
        vm_assembler_add_filter(code, rb_str_intern(filter), argument.start ? 1 : 0);
        rb_ary_push(filters, rb_ary_new_from_args(2, filter, args));
    }
    return variable_from_parse(parser->markup, parser->context, parser->line, value, filters);
}

typedef struct {
    native_parser_t *parser;
    const native_parser_t *name_end;
    const native_short_output_t *short_output;
    VALUE line;
    size_t index;
} native_output_t;

static VALUE native_emit_output(VALUE opaque)
{
    native_output_t *output = (void *)opaque;
    native_parser_t *parser = output->parser;
    vm_assembler_t *code = parser->code;
    vm_assembler_add_unique_variable(code, output->line, Qnil);
    code->protected_stack_size = code->stack_size;
    VALUE variable = output->short_output ? native_emit_short_output(parser, output->short_output) :
        native_variable_body_probed((VALUE)parser, output->name_end);
    if (NIL_P(variable)) return Qfalse;
    assert(code->stack_size == code->protected_stack_size + 1);
    vm_assembler_add_pop_write(code);
    vm_assembler_allocation_checkpoint();
    if (native_gc_changed(parser) || short_variable_tracing()) return Qfalse;

    ((VALUE *)code->constants.data)[output->index] = variable;
    // The single frozen String key is published only after guarded work.
    if (!NIL_P(parser->pending)) rb_hash_aset(parser->cache, parser->pending, parser->pending_value);
    RB_GC_GUARD(variable);
    return Qtrue;
}

bool native_compile_variable(variable_parse_args_t *args, VALUE line_number)
{
    if (NIL_P(output_methods) || !args->guard || short_variable_tracing()) return false;
    // Custom tags can observe the shared scanner. Avoid lexing an output
    // twice when this document already requires the regular parser.
    if (!args->guard->valid && parse_context_preserve_scanner(args->parse_context)) return false;
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    if (!NIL_P(native_parser_test_callback)) return false;
#endif
    size_t length = (size_t)(args->markup_end - args->markup);
    if (length > 256) return false;
    VALUE source = args->source;
    size_t offset = (size_t)((uintptr_t)args->markup - (uintptr_t)RSTRING_PTR(source));
    if (offset > (size_t)RSTRING_LEN(source) || length > (size_t)RSTRING_LEN(source) - offset) return false;
    int coderange = ENC_CODERANGE_UNKNOWN;
    rb_str_coderange_scan_restartable(args->markup, args->markup_end, utf8_encoding, &coderange);
    if (coderange == ENC_CODERANGE_BROKEN || coderange == ENC_CODERANGE_UNKNOWN) return false;

    vm_assembler_t *code = args->code;
    size_t gc = liquid_gc_count();
    native_parser_t parser = {
        .source = source, .pending = Qnil, .operation = N_SHORT_VARIABLE, .position = offset,
        .length = offset + length, .code = code, .guarded = true, .compact_pending = true, .initial_gc_count = gc,
    };
    native_parser_t probe = parser, name_end;
    native_short_output_t short_output = {0};
    bool quick = !liquid_stack_check() && native_short_output(parser, &short_output);
    if ((!quick && !native_validate_variable(&probe, &name_end)) || !native_output_guard(args, gc)) return false;
    parser.cache = args->guard->cache;
    parser.context = args->parse_context;
    parser.line = rb_ivar_get(parser.context, id_ivar_line_number);
    parser.markup = native_slice(&parser, offset, offset + length);
    if (native_gc_changed(&parser) || short_variable_tracing()) return false;

    // Reserve the rescue node's private slot first. The eager Variable is only
    // published there after its AST and bytecode have both been constructed.
    vm_assembler_t saved = *code;
    size_t instruction_size = c_buffer_size(&code->instructions);
    size_t index = c_buffer_size(&code->constants) / sizeof(VALUE);
    native_output_t output = { &parser, &name_end, quick ? &short_output : NULL, line_number, index };
    int state = 0;
    VALUE emitted = rb_protect(native_emit_output, (VALUE)&output, &state);
    if (state || !RTEST(emitted)) {
        native_restore_output(code, &saved, instruction_size, index);
        args->guard->valid = false;
        if (state) rb_jump_tag(state);
        return false;
    }

#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    native_compiled_outputs++;
#endif
    if (native_gc_changed(&parser)) args->guard->valid = false;
    RB_GC_GUARD(parser.pending);
    RB_GC_GUARD(parser.pending_value);
    RB_GC_GUARD(source);
    return true;
}
#else
bool native_compile_variable(variable_parse_args_t *args, VALUE line_number) { return false; }
#endif

bool native_line_increment_available(void)
{
#ifdef LIQUID_HAVE_SHORT_VARIABLE_GUARDS
    return short_event_flags && short_local_events && !short_variable_tracing() &&
        liquid_method_basic_definition_p(rb_cInteger, rb_intern("+")) &&
        rb_method_boundp(rb_cInteger, rb_intern("+"), 3) == 1;
#else
    return false;
#endif
}

static VALUE native_parser_tracing(VALUE self)
{
    // Portable frontend checks methods before and after construction; the
    // single-operation optimization above requires the optional tracing flag.
    return Qfalse;
}


static VALUE native_variable_candidate(VALUE self, VALUE markup, VALUE context)
{
    VALUE candidate = native_frontend_candidate(self, markup);
    if (!RTEST(candidate)) native_record_stats(self, context, ID2SYM(rb_intern("guard_cost")));
    return candidate;
}

static VALUE native_case_candidate(VALUE self, VALUE markup, VALUE cache)
{
    if (!RB_TYPE_P(markup, T_STRING) || CLASS_OF(markup) != rb_cString ||
        rb_enc_get_index(markup) != utf8_encoding_index) return Qfalse;
    long length = RSTRING_LEN(markup);
    if (length < 64) return Qfalse;
    const unsigned char *source = (const unsigned char *)RSTRING_PTR(markup);
    if (!native_alpha(source[0])) return Qfalse;
    int selectors = 0;
    unsigned char quote = 0;
    for (long i = 0; i < length; i++) {
        unsigned char c = source[i];
        if (quote == c) quote = 0;
        else if (!quote && (c == '\'' || c == '"')) quote = c;
        else if (!quote && (c == '.' || c == '[')) selectors++;
    }
    if (selectors < 16) return Qfalse;
    if (RTEST(cache)) {
        if (CLASS_OF(cache) != rb_cHash || !liquid_method_basic_definition_p(rb_cHash, rb_intern("key?")) ||
            !liquid_method_basic_definition_p(rb_cHash, rb_intern("[]"))) return Qfalse;
        if (rb_hash_lookup2(cache, markup, Qundef) != Qundef) return Qfalse;
    }
    return Qtrue;
}

static VALUE native_case_expression(int argc, VALUE *argv, VALUE self)
{
    if (argc == 1 && !rb_keyword_given_p() && rb_obj_class(self) == native_case_class) {
        VALUE context = rb_ivar_get(self, rb_intern("@parse_context"));
        VALUE cache = rb_ivar_get(context, id_cache_native);
        if (!parse_context_preserve_scanner(context) && RTEST(native_case_candidate(Qnil, argv[0], cache))) {
            VALUE helpers = rb_const_get(mLiquidC, rb_intern("NativeTags"));
            VALUE result = rb_funcall(helpers, rb_intern("try_case_expression"), 2, self, argv[0]);
            if (!NIL_P(result)) return RARRAY_AREF(result, 0);
        }
    }
    return rb_call_super_kw(argc, argv, RB_PASS_CALLED_KEYWORDS);
}


static VALUE native_install_header_parser(VALUE self, VALUE original, VALUE for_tag)
{
    return Qnil;
}

static VALUE native_install_strict_context(VALUE self)
{
    return Qnil;
}

static VALUE native_install_case_parser(VALUE self)
{
    rb_define_private_method(native_case_class, "parse_expression", native_case_expression, -1);
    return Qnil;
}

static VALUE native_variable_frontend(VALUE self, VALUE markup, VALUE context, VALUE variable)
{
    if (!native_variable_ready || parse_context_preserve_scanner(context)) return Qnil;
#ifdef LIQUID_HAVE_SHORT_VARIABLE_GUARDS
    VALUE result = native_short_variable(markup, context, variable);
    if (!NIL_P(result)) return result;
#endif
    if (!RTEST(native_variable_candidate(self, markup, context))) return Qnil;
    VALUE helper = rb_const_get(mLiquidC, rb_intern("NativeParser"));
    return rb_funcall(helper, rb_intern("parse"), 3, markup, context, variable);
}

static VALUE native_variable_frontend_method(VALUE self, VALUE markup)
{
    VALUE context = rb_ivar_get(self, id_parse_context_native);
    return native_variable_frontend(mLiquidC, markup, context, self);
}

static VALUE native_enable_variable_frontend(VALUE self)
{
    native_variable_ready = true;
    return Qnil;
}

bool native_compiler_guard(variable_parse_args_t *args) { return false; }
VALUE native_warn_tag_header(VALUE klass, VALUE name, VALUE markup, VALUE context)
{
#if defined(LIQUID_HAVE_SHORT_VARIABLE_GUARDS) && defined(HAVE_RB_AUTOLOAD_P) && defined(HAVE_RB_GC_COUNT) && defined(HAVE_RB_METHOD_BASIC_DEFINITION_P)
    return warn_tag_header(klass, name, markup, context);
#else
    return Qundef;
#endif
}
bool native_include_class_p(VALUE klass) { return false; }
VALUE native_parse_include(variable_parse_args_t *args, VALUE klass, VALUE name, VALUE markup) { return Qundef; }
VALUE native_parse_capture(variable_parse_args_t *args, VALUE klass, VALUE name, VALUE markup) { return Qundef; }
bool native_assignment_class_p(VALUE klass) { return false; }
VALUE native_parse_assignment(variable_parse_args_t *args, VALUE klass, VALUE name, VALUE markup) { return Qundef; }
bool native_control_guard(variable_parse_args_t *args) { return false; }
VALUE native_registered_tag(variable_parse_args_t *args, VALUE environment, VALUE name) { return Qundef; }
VALUE native_control_header(variable_parse_args_t *args, VALUE markup, int kind, bool commit) { return Qnil; }
void native_control_commit(variable_parse_args_t *args, VALUE header) {}
void native_control_for_fields(VALUE tag, VALUE payload) {}
void native_control_attach(variable_parse_args_t *args, VALUE condition, VALUE body) {}
int native_control_kind(VALUE klass) { return 0; }
VALUE native_control_else(variable_parse_args_t *args) { return Qnil; }
void native_control_finish(variable_parse_args_t *args, VALUE tag, int kind) {}
bool native_control_condition(VALUE node) { return false; }
bool variable_render_methods_standard(void) { return liquid_vm_render_methods_standard(); }
bool variable_render_traced(void) { return true; }
bool variable_render_hooks_traced(void)
{
#ifdef LIQUID_HAVE_SHORT_VARIABLE_GUARDS
    return (short_event_flags && *short_event_flags) || (short_local_events && *short_local_events);
#else
    return false;
#endif
}
bool variable_output_method_standard(void) { return false; }

void liquid_define_native_parser(void)
{
#ifdef HAVE_DLSYM
    native_hash_compare_by_id = (VALUE (*)(VALUE))dlsym(RTLD_DEFAULT, "rb_hash_compare_by_id_p");
    native_public_const_defined = (int (*)(VALUE, ID))dlsym(RTLD_DEFAULT, "rb_public_const_defined_from");
#endif
    native_const_class = native_capture_constant(mLiquid, "Const");
    rb_global_variable(&native_const_class);
    native_empty_array = rb_intern("EMPTY_ARRAY");
    native_string_match = rb_intern("===");
#ifdef LIQUID_HAVE_SHORT_VARIABLE_GUARDS
    short_method_entry = (const struct rb_method_entry_struct *(*)(VALUE, ID))dlsym(RTLD_DEFAULT, "rb_method_entry");
    short_event_flags = dlsym(RTLD_DEFAULT, "ruby_vm_event_flags");
    short_local_events = dlsym(RTLD_DEFAULT, "ruby_vm_event_local_num");
    short_methods = output_methods = Qnil;
    if (short_method_entry && short_event_flags && short_local_events && native_hash_compare_by_id) {
        VALUE *short_roots[] = {
            &short_methods, &short_constants, &short_constant_reader, &short_validator, &short_scanner_class,
            &output_methods, &output_validator,
        };
        for (size_t i = 0; i < sizeof(short_roots) / sizeof(short_roots[0]); i++) {
            *short_roots[i] = Qnil;
            rb_global_variable(short_roots[i]);
        }
        short_document_id = rb_intern("document_body");
        short_cache_option = rb_intern("expression_cache");
        output_stats_callbacks = rb_intern("stats_callbacks");
        short_accepted = rb_intern("accepted");
        short_modes[0] = rb_intern("lax");
        short_modes[1] = rb_intern("warn");
        short_modes[2] = rb_intern("strict");
        rb_define_private_method(rb_singleton_class(mLiquidC), "native_register_short_variable_guards",
            native_register_short_variable_guards, 7);
#if defined(HAVE_RB_AUTOLOAD_P) && defined(HAVE_RB_GC_COUNT) && defined(HAVE_RB_METHOD_BASIC_DEFINITION_P)
        for (size_t i = 0; i < WARN_TAG_COUNT; i++) {
            rb_global_variable(&warn_tags[i].klass);
            rb_global_variable(&warn_tags[i].methods);
            rb_global_variable(&warn_tags[i].validator);
            rb_global_variable(&warn_tags[i].constants);
        }
        warn_tag_name = rb_intern("@tag_name");
        warn_tag_markup = rb_intern("@markup");
        warn_tag_blank = rb_intern("@blank");
        warn_tag_blocks = rb_intern("@blocks");
        warn_tag_to = rb_intern("@to");
        warn_tag_from = rb_intern("@from");
        warn_tag_for_block = rb_intern("@for_block");
        warn_tag_else_block = rb_intern("@else_block");
        warn_tag_new_body = rb_intern("new_body");
        warn_tag_attach = rb_intern("attach");
        warn_base_tag = native_capture_constant(mLiquid, "Tag");
        warn_base_block = native_capture_constant(mLiquid, "Block");
        rb_global_variable(&warn_base_tag);
        rb_global_variable(&warn_base_block);
        rb_define_private_method(rb_singleton_class(mLiquidC), "native_register_warn_tag", native_register_warn_tag, 5);
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
        rb_define_private_method(rb_singleton_class(mLiquidC), "native_warn_tag_counts", native_warn_tag_counts, 0);
        rb_global_variable(&warn_tag_test_callback);
        rb_define_private_method(rb_singleton_class(mLiquidC), "native_warn_tag_test_callback=", native_set_warn_tag_test_callback, 1);
#endif
#endif
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
        rb_define_private_method(rb_singleton_class(mLiquidC), "native_compiled_output_count", native_compiled_output_count, 0);
#endif
    }
#endif
#ifdef LIQUID_C_TEST_ALLOC_FAILURES
    rb_global_variable(&native_parser_test_callback);
    rb_define_singleton_method(mLiquidC, "native_parser_test_callback=", native_set_parser_test_callback, 1);
#endif
    VALUE *roots[] = { &native_expression_class, &native_parser_class, &native_condition_class, &native_literals, &native_unbound_class };
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) rb_global_variable(roots[i]);
    native_unbound_class = Qnil;
#ifndef HAVE_RB_AUTOLOAD_P
    rb_global_variable(&native_autoload_reader);
    ID autoload_query = rb_intern("autoload?"), module_instance_method = rb_intern("instance_method");
    if (liquid_method_basic_definition_p(CLASS_OF(rb_cModule), module_instance_method) &&
        liquid_method_basic_definition_p(rb_cModule, autoload_query)) {
        VALUE unbound = rb_funcall(rb_cModule, module_instance_method, 1, ID2SYM(autoload_query));
        ID reader_bind_call = rb_intern("bind_call");
        if (liquid_method_basic_definition_p(CLASS_OF(unbound), reader_bind_call))
            native_autoload_reader = liquid_method_handle(rb_obj_method(unbound, ID2SYM(reader_bind_call)));
        RB_GC_GUARD(unbound);
    }
#endif
    native_expression_class = native_capture_constant(mLiquid, "Expression");
    native_parser_class = native_capture_constant(mLiquid, "Parser");
    native_condition_class = native_capture_constant(mLiquid, "Condition");
    native_literals = native_capture_constant(native_expression_class, "LITERALS");
    const char *properties[] = { "compare_by_identity?", "default_proc", "default" };
    ID instance_method = rb_intern("instance_method"), bind_call = rb_intern("bind_call");
    for (size_t i = 0; i < sizeof(properties) / sizeof(properties[0]); i++) {
        rb_global_variable(&native_hash_readers[i]);
        native_hash_readers[i] = Qnil;
        ID property = rb_intern(properties[i]);
        if (!liquid_method_basic_definition_p(CLASS_OF(rb_cHash), instance_method) ||
            !liquid_method_basic_definition_p(rb_cHash, property)) continue;
        VALUE unbound = rb_funcall(rb_cHash, instance_method, 1, ID2SYM(property));
        native_unbound_class = CLASS_OF(unbound);
        if (!liquid_method_basic_definition_p(native_unbound_class, bind_call)) continue;
        VALUE reader = liquid_method_handle(rb_obj_method(unbound, ID2SYM(bind_call)));
        if (liquid_method_basic_definition_p(CLASS_OF(unbound), bind_call) &&
            liquid_method_basic_definition_p(rb_cHash, property)) native_hash_readers[i] = reader;
        RB_GC_GUARD(unbound);
    }
    const char *strings[] = { "strip", "start_with?", "end_with?", "scan", "match", "[]", "freeze", "<<", "==", "hash", "eql?" };
    for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) native_guard_primitive(&rb_cString, strings[i]);
    const char *arrays[] = { "all?", "shift", "each_index", "[]", "<<", "include?", "each", "==" };
    for (size_t i = 0; i < sizeof(arrays) / sizeof(arrays[0]); i++) native_guard_primitive(&rb_cArray, arrays[i]);
    native_guard_primitive(&cLiquidVariableLookup, "freeze");
    native_guard_primitive(&rb_cHash, "[]");
    native_guard_primitive(&rb_cHash, "[]=");
    native_guard_primitive(&rb_cHash, "key?");
    native_guard_primitive(&rb_cInteger, "<<");
    native_guard_primitive(&rb_cInteger, "|");
    native_guard_primitive(&rb_cNilClass, "==");
    native_guard_primitive(&rb_cRegexp, "===");
    native_guard_primitive(&rb_cRegexp, "match");
    native_guard_primitive(&rb_cObject, "is_a?");
    native_guard_primitive(&rb_cObject, "freeze");
    const char *integers[] = { "+", "-", "==", "!=", "<", ">", ">=" };
    for (size_t i = 0; i < sizeof(integers) / sizeof(integers[0]); i++) native_guard_primitive(&rb_cInteger, integers[i]);
    const char *symbols[] = { "==", "!=", "===" };
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) native_guard_primitive(&rb_cSymbol, symbols[i]);
    short_primitive_guard_count = primitive_guard_count;

    // The full frontend also handles numeric, bracket, range and keyword
    // expressions. The short parser rejects these in its syntax preflight.
    const char *other_strings[] = { "to_f", "=~", "byteslice", "length", "dup", "initialize_copy", "initialize_dup" };
    for (size_t i = 0; i < sizeof(other_strings) / sizeof(other_strings[0]); i++)
        native_guard_primitive(&rb_cString, other_strings[i]);
    const char *other_arrays[] = { "each_with_index", "push", "reverse_each", "[]=", "size" };
    for (size_t i = 0; i < sizeof(other_arrays) / sizeof(other_arrays[0]); i++)
        native_guard_primitive(&rb_cArray, other_arrays[i]);
    native_guard_primitive(&cLiquidRangeLookup, "freeze");
    native_guard_primitive(&rb_cRange, "freeze");
    native_guard_primitive(&rb_cHash, "each");
    native_guard_primitive(&rb_cHash, "size");
    native_guard_primitive(&rb_cInteger, "&");
    native_guard_primitive(&rb_cInteger, "<=>");
    native_guard_primitive(&rb_cInteger, "freeze");
    native_guard_primitive(&rb_cFloat, "freeze");
    native_guard_primitive(&rb_cRegexp, "match?");
    native_guard_primitive(&native_condition_class, "send");
    native_guard_primitive(&rb_cMatch, "[]");
    id_string_scanner = rb_intern("@string_scanner");
    id_new_native = rb_intern("new");
    id_allocate_native = rb_intern("allocate");
    id_parser_loop = rb_intern("loop");
    id_disabled_native = rb_intern("@liquid_c_nodes_disabled");
    id_mode_native = rb_intern("@error_mode");
    id_cache_native = rb_intern("@expression_cache");
    id_options_native = rb_intern("@options");
    id_parse_context_native = rb_intern("@parse_context");
    id_stats_native = rb_intern("native_parser_stats");
    id_enabled_native = rb_intern("@enabled");
    const char *for_fields[] = { "@variable_name", "@collection_name", "@name", "@reversed", "@from", "@limit" };
    for (size_t i = 0; i < 6; i++) id_for_fields[i] = rb_intern(for_fields[i]);
    rb_global_variable(&native_if_class);
    rb_global_variable(&native_unless_class);
    rb_global_variable(&native_for_class);
    rb_global_variable(&native_original_if);
    rb_global_variable(&native_original_for);
    rb_global_variable(&native_context_class);
    rb_global_variable(&native_case_class);
    native_context_class = rb_const_get(mLiquid, rb_intern("ParseContext"));
    native_case_class = rb_const_get(mLiquid, rb_intern("Case"));
    native_if_class = rb_const_get(mLiquid, rb_intern("If"));
    native_unless_class = rb_const_get(mLiquid, rb_intern("Unless"));
    native_for_class = rb_const_get(mLiquid, rb_intern("For"));
    rb_define_singleton_method(mLiquidC, "native_install_case_parser", native_install_case_parser, 0);
    rb_define_singleton_method(mLiquidC, "native_install_header_parser", native_install_header_parser, 2);
    rb_define_singleton_method(mLiquidC, "native_install_strict_context", native_install_strict_context, 0);
    rb_define_singleton_method(mLiquidC, "native_parser_tracing?", native_parser_tracing, 0);
    rb_define_singleton_method(mLiquidC, "native_variable_frontend", native_variable_frontend, 3);
    rb_define_private_method(rb_const_get(mLiquid, rb_intern("Variable")), "liquid_c_native_parse", native_variable_frontend_method, 1);
    rb_define_singleton_method(mLiquidC, "native_enable_variable_frontend", native_enable_variable_frontend, 0);
    rb_define_singleton_method(mLiquidC, "native_constant_matches?", native_constant_matches, 4);
    rb_define_singleton_method(mLiquidC, "native_public_method?", native_public_method, 2);
    rb_define_singleton_method(mLiquidC, "native_frontend_candidate?", native_frontend_candidate, 1);
    rb_define_singleton_method(mLiquidC, "native_variable_candidate?", native_variable_candidate, 2);
    id_name = rb_intern("@name");
    id_lookups = rb_intern("@lookups");
    id_commands = rb_intern("@command_flags");
    id_start = rb_intern("@start_obj");
    id_end = rb_intern("@end_obj");
    rb_define_singleton_method(mLiquidC, "native_parse_variable", native_parse_variable, 2);
    rb_define_singleton_method(mLiquidC, "native_parse_condition", native_parse_condition, 2);
    rb_define_singleton_method(mLiquidC, "native_parse_for", native_parse_for, 2);
    rb_define_singleton_method(mLiquidC, "native_parse_expression", native_parse_expression, 2);
    rb_define_singleton_method(mLiquidC, "native_case_candidate?", native_case_candidate, 2);
    rb_define_singleton_method(mLiquidC, "native_publish_cache", native_publish_cache, 2);
    rb_define_singleton_method(mLiquidC, "native_record_stats", native_record_stats, 2);
}
