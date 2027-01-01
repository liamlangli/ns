#pragma once
#include <stddef.h>
#include <dispatch/dispatch.h>
#include <pthread.h>

// Private to ns_ssa.c. Reuse checked bodies only in an opted-in native build.
// The VM still parses imports, declarations, layouts and top-level code. The
// semantic stream holds resolved fields only, never VM handles or AST pointers.


typedef struct {
    u8 *data;
    i32 len;
    u8 *replacement;
} ns_front_record;

typedef struct {
    ns_front_record *records;
    u8 *buffers[NS_FRONT_GROUPS];
    const char *kind;
    i32 count;
    i32 hits, misses;
} ns_front_table;

// Each checked-body record starts with three digests, followed by the
// resolved AST annotations. Bodies that add symbols are checked normally.
typedef struct {
    ns_inc_digest body, raw, lexical;
} ns_front_type_header;

typedef struct {
    ns_inc_digest raw, digest;
    ns_bool ready;
} ns_front_source;

typedef struct ns_front_cache {
    ns_front_table types, ir;
    ns_inc_hash environment;
    ns_inc_digest *body_keys;
    ns_front_source *sources;
    ns_inc_digest lowering;
    f64 type_key_ms, annotations_ms, ir_key_ms, decode_ms, imports_ms;
    i32 lexical_hits;
} ns_front_cache;

static void ns_front_append(u8 **out, const void *src, size_t size) {
    if (!size) return;
    ns_array_ensure(*out, size);
    memcpy(*out + ns_array_length(*out), src, size);
    ns_array_header(*out)->len += size;
}

typedef struct {
    ns_front_table *table;
    const char *dir;
} ns_front_load;

static void ns_front_load_group(void *context, size_t group) {
    ns_front_load *job = context;
    ns_front_table *t = job->table;
    i32 g = (i32)group;
    char path[PATH_MAX];
    if (!ns_inc_path(path, job->dir, t->kind, ns_str_null, g)) return;
    int length;
    u8 *bytes = t->buffers[g] = ns_inc_load(path, &length);
    for (i32 at = 0; at <= length - 8;) {
        i32 id, n;
        memcpy(&id, bytes + at, 4);
        memcpy(&n, bytes + at + 4, 4);
        at += 8;
        if (id < 0 || id % NS_FRONT_GROUPS != g || n < 32 || n > length - at) break;
        if (id < t->count) t->records[id] = (ns_front_record){.data = bytes + at, .len = n};
        at += n;
    }
}

// A child forked from a compiler process cannot reuse the parent's
// libdispatch queues before exec. The serial reader has identical checks.
static pid_t ns_front_reader_pid;
static void ns_front_init_reader(void) {
    ns_front_reader_pid = getpid();
}

static void ns_front_open(ns_front_table *t, const char *dir, const char *kind, i32 count) {
    t->kind = kind;
    t->count = count;
    t->records = calloc(count, sizeof(*t->records));
    if (!t->records) return;
    // Each group only writes its buffer and records whose id maps to it.
    // dispatch_apply_f joins before any caller observes the table.
    ns_front_load job = {t, dir};
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, ns_front_init_reader);
    if (count < 32 * NS_FRONT_GROUPS || ns_front_reader_pid != getpid()) {
        for (i32 g = 0; g < NS_FRONT_GROUPS; ++g) ns_front_load_group(&job, g);
    } else {
        dispatch_apply_f(NS_FRONT_GROUPS, DISPATCH_APPLY_AUTO, &job, ns_front_load_group);
    }
}

static void ns_front_publish(ns_front_table *t, const char *dir) {
    if (!t->records) return;
    for (i32 g = 0; g < NS_FRONT_GROUPS; ++g) {
        ns_bool dirty = false;
        for (i32 i = g; i < t->count; i += NS_FRONT_GROUPS)
            if (t->records[i].replacement) { dirty = true; break; }
        char path[PATH_MAX];
        if (!dirty || !ns_inc_path(path, dir, t->kind, ns_str_null, g)) continue;
        u8 *out = NULL;
        for (i32 i = g; i < t->count; i += NS_FRONT_GROUPS) {
            ns_front_record *r = &t->records[i];
            i32 n = r->replacement ? (i32)ns_array_length(r->replacement) : r->len;
            if (!n) continue;
            ns_front_append(&out, &i, 4);
            ns_front_append(&out, &n, 4);
            ns_front_append(&out, r->replacement ? r->replacement : r->data, n);
        }
        if (ns_array_length(out) <= 64 * 1024 * 1024 - 32)
            ns_inc_store(path, out, (i32)ns_array_length(out));
        ns_array_free(out);
    }
}

static void ns_front_close(ns_front_table *t) {
    if (t->records) {
        for (i32 i = 0; i < t->count; ++i) ns_array_free(t->records[i].replacement);
        free(t->records);
    }
    for (i32 g = 0; g < NS_FRONT_GROUPS; ++g) free(t->buffers[g]);
}

static void ns_front_free(ns_front_cache *c) {
    if (!c) return;
    ns_front_close(&c->types);
    ns_front_close(&c->ir);
    free(c->sources);
    free(c->body_keys);
    free(c);
}

static void ns_front_prepare(void *user) {
    ns_ssa_builder *b = user;
    f64 start = ns_ssa_profile_phase_begin("interface_key");
    ns_ssa_inc_prepare(b);
    ns_ssa_profile_phase_end("interface_key", start);
    if (!b->incremental) return;
    i32 count = (i32)ns_array_length(b->vm->symbols);
    if (!count) return;
    ns_front_cache *c = calloc(1, sizeof(*c));
    if (!c) return;
    c->body_keys = calloc(count, sizeof(*c->body_keys));
    if (!c->body_keys) { free(c); return; }
    c->sources = calloc(count, sizeof(*c->sources));
    if (!c->sources) { free(c->body_keys); free(c); return; }
    b->m->front = c;
    c->environment = ns_inc_begin();
    ns_inc_bytes(&c->environment, &b->interface_key, sizeof(b->interface_key));
    ns_inc_bytes(&c->environment, &count, sizeof(count));
    start = ns_ssa_profile_phase_begin("read_types");
    ns_front_open(&c->types, b->incremental, "types-v4", count);
    ns_ssa_profile_phase_end("read_types", start);
}

// Return types can be inferred from prior bodies. New symbols also
// affect name resolution in subsequent bodies.
static void ns_front_effect(ns_ssa_builder *b, i32 id, ns_bool added) {
    ns_front_cache *c = b->m->front;
    ns_type t = b->vm->symbols[id].fn.ret;
    u32 signature[] = {id, t.type, t.index, t.ref, t.array, t.stack, t.mut,
                       (u32)ns_array_length(b->vm->symbols)};
    ns_inc_bytes(&c->environment, signature, sizeof(signature));
    if (added) ns_inc_bytes(&c->environment, &c->body_keys[id], sizeof(ns_inc_digest));
}

typedef struct {
    u8 *data;
    i32 left;
    u8 **out;
} ns_front_stream;

static int ns_front_field(ns_front_stream *s, void *p, size_t size) {
    if (s->out) ns_front_append(s->out, p, size);
    else {
        if (size > (size_t)s->left) return 0;
        memcpy(p, s->data, size);
        s->data += size;
        s->left -= size;
    }
    return 1;
}

#define NS_FRONT_FIELD(x) do { if (!ns_front_field(s, &(x), sizeof(x))) return 0; } while (0)
static int ns_front_annotations(ns_front_stream *s, ns_ast_ctx *ctx, ns_symbol *fn) {
    i32 ast = fn->fn.ast;
    i32 begin = ctx->nodes[ast].fn_def.body_begin;
    i32 count = ast - begin;
    NS_FRONT_FIELD(count);
    if (count != ast - begin) return 0;
    ns_type ret = fn->fn.ret;
    NS_FRONT_FIELD(ret);
    for (i32 i = begin; i < ast; ++i) {
        ns_ast_t *n = &ctx->nodes[i];
        switch (n->type) {
        case NS_AST_VAR_DEF: NS_FRONT_FIELD(n->var_def.type_size); NS_FRONT_FIELD(n->var_def.rt); break;
        case NS_AST_FIELD_DEF: NS_FRONT_FIELD(n->field_def.rt.index); break;
        case NS_AST_EXPR: NS_FRONT_FIELD(n->expr.type); break;
        case NS_AST_PRIMARY_EXPR: NS_FRONT_FIELD(n->primary_expr.t); break;
        case NS_AST_BINARY_EXPR: NS_FRONT_FIELD(n->binary_expr.rt); break;
        case NS_AST_MEMBER_EXPR: NS_FRONT_FIELD(n->member_expr.rt); break;
        case NS_AST_CALL_EXPR: NS_FRONT_FIELD(n->call_expr.rt); break;
        case NS_AST_CAST_EXPR: NS_FRONT_FIELD(n->cast_expr.rt); break;
        case NS_AST_GEN_EXPR: NS_FRONT_FIELD(n->gen_expr.rt); break;
        case NS_AST_ARRAY_EXPR: NS_FRONT_FIELD(n->array_expr.rt); break;
        default: break;
        }
    }
    if (s->left) return 0;
    fn->fn.ret = ret;
    return 1;
}

// Multiple shader entries can share a large transitive helper graph. Reuse
// the lexical digest from type checking within this compilation only. Keep
// the type environment out of the digest used by the shader dependency key.
static void ns_front_hash_source(ns_inc_hash *h, ns_front_cache *c, i32 id,
                                 ns_ast_ctx *unit, ns_ast_t *n) {
    ns_bool indexed = c && c->types.records && id >= 0 && id < c->types.count;
    ns_front_source fallback = {0};
    ns_front_source *src = indexed ? &c->sources[id] : &fallback;
    if (!src->ready) {
        // Exact source matches can reuse the lexical digest. A different
        // byte span must go back through the lexer, even at equal length.
        ns_front_record *r = indexed ? &c->types.records[id] : NULL;
        CC_SHA256(unit->source.data + n->state.f, n->fn_def.end_offset - n->state.f, src->raw.bytes);
        if (r && r->len >= (i32)sizeof(ns_front_type_header) &&
            !memcmp(&src->raw, r->data + offsetof(ns_front_type_header, raw), sizeof(src->raw))) {
            memcpy(&src->digest, r->data + offsetof(ns_front_type_header, lexical), sizeof(src->digest));
            ++c->lexical_hits;
        } else {
            ns_inc_hash lexical = ns_inc_begin();
            ns_ssa_inc_source(&lexical, unit, n->state.f, n->fn_def.end_offset);
            src->digest = ns_inc_end(lexical);
        }
        src->ready = true;
    }
    ns_inc_bytes(h, &src->digest, sizeof(src->digest));
}

static ns_bool ns_front_restore_type(void *user, i32 id) {
    ns_ssa_builder *b = user;
    ns_front_cache *c = b->m->front;
    if (!c || !c->types.records || id >= c->types.count) return false;
    ns_symbol *fn = &b->vm->symbols[id];
    ns_ast_t *n = &b->ctx->nodes[fn->fn.ast];
    if (n->type != NS_AST_FN_DEF) return false;
    f64 start = ns_profile.enabled ? ns_profile_now_ms() : 0;
    ns_inc_hash h = c->environment;
    ns_inc_bytes(&h, &id, sizeof(id));
    ns_inc_string(&h, fn->name);
    ns_front_hash_source(&h, c, id, b->ctx, n);
    c->body_keys[id] = ns_inc_end(h);
    if (ns_profile.enabled) c->type_key_ms += ns_profile_now_ms() - start;
    ns_front_record *r = &c->types.records[id];
    i32 header = sizeof(ns_front_type_header);
    if (r->len < header || memcmp(r->data, &c->body_keys[id], sizeof(ns_inc_digest))) return false;
    ns_front_stream stream = {.data = r->data + header, .left = r->len - header};
    if (ns_profile.enabled) start = ns_profile_now_ms();
    if (!ns_front_annotations(&stream, b->ctx, fn)) return false;
    if (ns_profile.enabled) c->annotations_ms += ns_profile_now_ms() - start;
    ns_front_effect(b, id, false);
    ++c->types.hits;
    return true;
}

static void ns_front_checked(void *user, i32 id, i32 previous_symbols) {
    ns_ssa_builder *b = user;
    ns_front_cache *c = b->m->front;
    if (!c || !c->types.records || id >= c->types.count) return;
    ns_symbol *fn = &b->vm->symbols[id];
    ns_bool added = (i32)ns_array_length(b->vm->symbols) != previous_symbols;
    ns_front_effect(b, id, added);
    ++c->types.misses;
    if (added || b->ctx->nodes[fn->fn.ast].type != NS_AST_FN_DEF) return;
    ns_front_record *r = &c->types.records[id];
    ns_front_stream stream = {.out = &r->replacement};
    ns_front_type_header header = {c->body_keys[id], c->sources[id].raw, c->sources[id].digest};
    ns_front_append(stream.out, &header, sizeof(header));
    ns_front_annotations(&stream, b->ctx, fn);
}

// Cache SSA before global lifetime analysis. Imports are replayed in source
// order (including duplicates) to preserve the module ABI and first-use order.
static void ns_front_open_ir(ns_ssa_builder *b) {
    ns_front_cache *c = b->m->front;
    if (!c || !c->types.records) return;
    ns_inc_hash h = c->environment;
    for (i32 i = 0; i < (i32)ns_array_length(b->ref_names); ++i)
        ns_inc_string(&h, b->ref_names[i]);
    c->lowering = ns_inc_end(h);
    f64 start = ns_ssa_profile_phase_begin("read_ir");
    ns_front_open(&c->ir, b->incremental, "ssa-v2", c->types.count);
    ns_ssa_profile_phase_end("read_ir", start);
}

static ns_inc_digest ns_front_ir_key(ns_ssa_builder *b, i32 id) {
    ns_front_cache *c = b->m->front;
    ns_inc_hash h = ns_inc_begin();
    ns_inc_bytes(&h, &c->lowering, 32);
    ns_inc_bytes(&h, &c->body_keys[id], 32);
    // Cached instruction locations can be shifted as a group, but a line
    // inserted inside a function shifts only part of it. Re-lower just that
    // function without changing the type environment of its callers.
    ns_ast_t *n = &b->ctx->nodes[b->vm->symbols[id].fn.ast];
    ns_inc_bytes(&h, b->ctx->source.data + n->state.f, n->fn_def.end_offset - n->state.f);
    return ns_inc_end(h);
}

static int ns_front_string(ns_front_stream *s, ns_str *text) {
    i32 n = text->len;
    NS_FRONT_FIELD(n);
    if (n < 0) return 0;
    if (s->out) ns_front_append(s->out, text->data, n);
    else {
        if (n > s->left) return 0;
        *text = n ? (ns_str){.data = (i8 *)s->data, .len = n} : ns_str_null;
        s->data += n;
        s->left -= n;
    }
    return 1;
}

// The local format deliberately contains no array headers or pointers.
// Bound counts by the remaining payload before allocating any arrays.
#define NS_FRONT_ARRAY(a) do { \
    i32 count_ = (i32)ns_array_length(a); \
    NS_FRONT_FIELD(count_); \
    if (count_ < 0 || (!s->out && (size_t)count_ > (size_t)s->left / sizeof(*(a)))) return 0; \
    if (!s->out && count_) ns_array_set_length(a, count_); \
    if (count_ && !ns_front_field(s, a, sizeof(*(a)) * count_)) return 0; \
} while (0)

// Never bake a copy of generated source into the caller's record. The
// dependency graph and source bytes belong to the shader cache. Only the
// compiler's own string objects (not equal user literals) are references.
static int ns_front_text(ns_front_stream *s, ns_ssa_builder *b, ns_ssa_inst *v) {
    if (v->op == NS_SSA_OP_CONST && v->token.type == NS_TOKEN_STR_LITERAL) {
        i32 index = -1, target = 0, stage = 0;
        if (s->out && v->name.data && v->name.data == v->token.val.data) {
            for (i32 i = 0; i < (i32)ns_array_length(b->shader_cache); ++i) {
                ns_ssa_shader_cache *item = &b->shader_cache[i];
                if (item->source.data != v->name.data) continue;
                index = item->fn_index;
                target = item->target;
                stage = item->stage;
                break;
            }
        }
        NS_FRONT_FIELD(index);
        if (index != -1) {
            NS_FRONT_FIELD(target);
            NS_FRONT_FIELD(stage);
            if (index < 0 || index >= b->m->front->types.count ||
                b->vm->symbols[index].type != NS_SYMBOL_FN ||
                target <= NS_SHADER_TARGET_UNKNOWN || target > NS_SHADER_SPIRV ||
                stage < NS_SHADER_STAGE_AUTO || stage > NS_SHADER_STAGE_COMPUTE) return 0;
            if (!s->out) {
                ns_str text = ns_ssa_shader_source(b, index, target, stage);
                v->name = v->token.val = text;
            }
            return 1;
        }
    }
    return ns_front_string(s, &v->name) && ns_front_string(s, &v->module) &&
           ns_front_string(s, &v->token.val);
}

static int ns_front_ir(ns_front_stream *s, ns_ssa_builder *b, ns_ssa_fn *fn) {
    ns_ast_state origin = b->ctx->nodes[fn->ast].state;
    i32 old_ast = fn->ast, old_line = origin.l, old_pos = origin.f;
    NS_FRONT_FIELD(old_ast);
    NS_FRONT_FIELD(old_line);
    NS_FRONT_FIELD(old_pos);
    NS_FRONT_FIELD(fn->ret);
    NS_FRONT_FIELD(fn->entry);
    NS_FRONT_ARRAY(fn->params);
    i32 blocks = (i32)ns_array_length(fn->blocks);
    NS_FRONT_FIELD(blocks);
    if (blocks <= 0 || (!s->out && blocks > s->left / 20)) return 0;
    if (!s->out) {
        ns_array_set_length(fn->blocks, blocks);
        memset(fn->blocks, 0, blocks * sizeof(*fn->blocks));
    }
    for (i32 i = 0; i < blocks; ++i) {
        ns_ssa_block *bb = &fn->blocks[i];
        NS_FRONT_FIELD(bb->id);
        NS_FRONT_FIELD(bb->ast);
        NS_FRONT_FIELD(bb->terminated);
        NS_FRONT_ARRAY(bb->insts);
        NS_FRONT_ARRAY(bb->preds);
        NS_FRONT_ARRAY(bb->succs);
        if (!s->out && bb->ast > 0) bb->ast += fn->ast - old_ast;
    }
    i32 count = (i32)ns_array_length(fn->insts);
    NS_FRONT_FIELD(count);
    if (count < 0 || (!s->out && count > s->left / 48)) return 0;
    if (!s->out && count) {
        ns_array_set_length(fn->insts, count);
        memset(fn->insts, 0, count * sizeof(*fn->insts));
    }
    for (i32 i = 0; i < count; ++i) {
        ns_ssa_inst *v = &fn->insts[i];
        // All scalar instruction fields precede the first string. Token
        // text and phi edges are variable length and encoded separately.
        if (!ns_front_field(s, v, offsetof(ns_ssa_inst, name))) return 0;
        NS_FRONT_FIELD(v->token.type);
        NS_FRONT_FIELD(v->token.suffix);
        NS_FRONT_FIELD(v->token.line);
        NS_FRONT_FIELD(v->token.line_start);
        if (!ns_front_text(s, b, v)) return 0;
        NS_FRONT_ARRAY(v->phi_edges);
        if (!s->out) {
            if (v->ast > 0) v->ast += fn->ast - old_ast;
            if (v->token.line > 0) {
                v->token.line += origin.l - old_line;
                v->token.line_start += origin.f - old_pos;
            }
        }
    }
    return 1;
}

// A function and its private block bodies are emitted consecutively. The
// semantic pass still creates the block symbols and capture layouts. Replay
// all bodies in order, rebasing each against its own current AST origin.
static int ns_front_group(ns_front_stream *s, ns_ssa_builder *b, ns_ssa_fn *owner,
                          i32 **imports, i32 **blocks, ns_ssa_fn **children) {
    NS_FRONT_ARRAY(*imports);
    NS_FRONT_ARRAY(*blocks);
    if (!ns_front_ir(s, b, owner)) return 0;
    i32 count = (i32)ns_array_length(*blocks);
    if (s->out) {
        if ((owner - b->m->fns) + 1 + count != (i32)ns_array_length(b->m->fns)) return 0;
    } else if (count) {
        if (count > s->left / 32 || count > (i32)ns_array_length(b->vm->symbols)) return 0;
        ns_array_set_length(*children, count);
        memset(*children, 0, sizeof(**children) * count);
    }
    for (i32 i = 0; i < count; ++i) {
        i32 index = (*blocks)[i];
        if (index < 0 || index >= (i32)ns_array_length(b->vm->symbols)) return 0;
        ns_symbol *sym = &b->vm->symbols[index];
        // A capture-free block is represented by an anonymous function.
        if (sym->type != NS_SYMBOL_BLOCK && sym->type != NS_SYMBOL_FN) return 0;
        ns_fn_symbol *block = ns_symbol_get_fn(sym);
        if (block->ctx != b->ctx || block->ast != 0) return 0;
        i32 ast = block->body;
        if (ast < b->ctx->nodes[owner->ast].fn_def.body_begin || ast >= owner->ast) return 0;
        ns_ssa_fn *child = s->out ? &owner[1 + i] : &(*children)[i];
        if (s->out) {
            if (child->ast != ast) return 0;
        } else {
            child->name = ns_ssa_owned_fmt(b, "$b%d", index);
            child->ast = ast;
        }
        if (!ns_front_ir(s, b, child)) return 0;
    }
    return s->left == 0;
}
#undef NS_FRONT_ARRAY

static ns_bool ns_front_restore_ir(ns_ssa_builder *b, i32 id) {
    ns_front_cache *c = b->m->front;
    if (!c || !c->ir.records || id < 0 || id >= c->ir.count) return false;
    ns_front_record *r = &c->ir.records[id];
    f64 start = ns_profile.enabled ? ns_profile_now_ms() : 0;
    ns_inc_digest key = ns_front_ir_key(b, id);
    if (ns_profile.enabled) c->ir_key_ms += ns_profile_now_ms() - start;
    ns_symbol *sym = &b->vm->symbols[id];
    if (r->len >= 32 && !memcmp(&key, r->data, 32)) {
        ns_front_stream stream = {.data = r->data + 32, .left = r->len - 32};
        ns_ssa_fn fn = {.name = sym->name, .ast = sym->fn.ast};
        i32 *imports = NULL, *blocks = NULL;
        ns_ssa_fn *children = NULL;
        if (ns_profile.enabled) start = ns_profile_now_ms();
        int ok = ns_front_group(&stream, b, &fn, &imports, &blocks, &children);
        ns_array_free(blocks);
        for (i32 i = 0; ok && i < (i32)ns_array_length(imports); ++i)
            if (imports[i] < 0 || imports[i] >= c->types.count) ok = 0;
        if (ns_profile.enabled) c->decode_ms += ns_profile_now_ms() - start;
        if (ok) {
            if (ns_profile.enabled) start = ns_profile_now_ms();
            for (i32 i = 0; i < (i32)ns_array_length(imports); ++i)
                ns_ssa_record_import(b, &b->vm->symbols[imports[i]]);
            if (ns_profile.enabled) c->imports_ms += ns_profile_now_ms() - start;
            ns_array_free(imports);
            i32 owner = (i32)ns_array_length(b->m->fns);
            ns_array_push(b->m->fns, fn);
            for (i32 i = 0; i < (i32)ns_array_length(children); ++i)
                ns_array_push(b->m->fns, children[i]);
            ns_array_free(children);
            b->fn = &b->m->fns[owner];
            ++c->ir.hits;
            return true;
        }
        ns_array_free(imports);
        for (i32 i = 0; i < (i32)ns_array_length(children); ++i) ns_ssa_fn_free(&children[i]);
        ns_array_free(children);
        ns_ssa_fn_free(&fn);
    }
    ++c->ir.misses;
    b->fresh_body = false;
    b->track_body = true;
    return false;
}

static void ns_front_record_ir(ns_ssa_builder *b, i32 id) {
    if (!b->track_body) return;
    b->track_body = false;
    if (!b->fresh_body && !ns_return_is_error(b->fold_error)) {
        ns_front_cache *c = b->m->front;
        ns_inc_digest key = ns_front_ir_key(b, id);
        ns_front_record *r = &c->ir.records[id];
        ns_front_stream stream = {.out = &r->replacement};
        ns_front_append(stream.out, &key, 32);
        if (!ns_front_group(&stream, b, b->fn, &b->body_imports, &b->body_blocks, NULL))
            ns_array_free(r->replacement);
    }
    ns_array_free(b->body_imports);
    ns_array_free(b->body_blocks);
}
#undef NS_FRONT_FIELD
