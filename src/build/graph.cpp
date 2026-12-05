#include "build/graph.h"
#include "zc/str.h"
#include <stdio.h>
#include <stdlib.h>

namespace sb {

static char* dup_str(const char* s) {
    if (!s) return nullptr;
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static u64 path_hash(const char* p) {
    char buf[PATH_CAP];
    u32 i = 0;
    for (; p[i] && i < PATH_CAP - 1; i++) {
        char c = p[i];
        buf[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
    }
    buf[i] = 0;
    return hash64(buf, i);
}

void graph_init(Graph* g) { memset(g, 0, sizeof(*g)); }

static void free_list(Vec<char*>* v) {
    for (u32 i = 0; i < v->count; i++) free(v->data[i]);
    vec_free(v);
}

void graph_free(Graph* g) {
    for (u32 i = 0; i < g->nodes.count; i++) free(g->nodes.data[i].path);
    for (u32 i = 0; i < g->edges.count; i++) {
        Edge* e = &g->edges.data[i];
        free(e->desc);
        free(e->cmdline);
        free_list(&e->extra_cmds);
        free(e->cwd);
        free(e->source);
        free(e->depfile);
        free(e->rspfile);
        free(e->rsp);
        vec_free(&e->ins);
        vec_free(&e->implicit);
        vec_free(&e->order_only);
        vec_free(&e->outs);
    }
    vec_free(&g->nodes);
    vec_free(&g->edges);
    hm_free(&g->by_path);
    vec_free(&g->defaults);
    free_list(&g->target_names);
    vec_free(&g->target_nodes);
    free_list(&g->manifest_files);
    for (u32 i = 0; i < g->gen_files.count; i++) {
        free(g->gen_files.data[i].path);
        free(g->gen_files.data[i].content);
    }
    vec_free(&g->gen_files);
    memset(g, 0, sizeof(*g));
}

// ASCII case-insensitive equality (paths are normalized, so separators already agree).
static bool path_eq(const char* a, const char* b) {
    for (;; a++, b++) {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return false;
        if (!x) return true;
    }
}

u32 graph_node(Graph* g, const char* path) {
    char norm[PATH_CAP];
    str_copy(norm, sizeof(norm), path);
    path_normalize(norm);
    // Linear probing on the hash: collisions keep looking at hash + k (stored as distinct keys).
    u64 h = path_hash(norm);
    for (u64 k = h;; k++) {
        if (k == HM_EMPTY) continue;
        u32 idx;
        if (!hm_get(&g->by_path, k, &idx)) {
            char* dup = dup_str(norm);
            Node* n = dup ? vec_push(&g->nodes) : nullptr;
            if (!n) {
                free(dup);
                return ~0u;
            }
            n->path = dup;
            n->producer = -1;
            u32 id = g->nodes.count - 1;
            if (!hm_put(&g->by_path, k, id)) {
                free(dup);
                g->nodes.count--;
                return ~0u;
            }
            return id;
        }
        if (path_eq(g->nodes.data[idx].path, norm)) return idx;
    }
}

Edge* graph_add_edge(Graph* g, u8 kind) {
    Edge* e = vec_push(&g->edges);
    if (!e) return nullptr;
    e->kind = kind;
    return e;
}

bool graph_link_outputs(Graph* g, u32 e, char* err, u32 cap) {
    Edge* ed = &g->edges.data[e];
    for (u32 i = 0; i < ed->outs.count; i++) {
        Node* n = &g->nodes.data[ed->outs.data[i]];
        if (n->producer >= 0 && (u32)n->producer != e) {
            snprintf(err, cap, "%s is produced by two commands (%s, %s)", n->path,
                     g->edges.data[n->producer].desc ? g->edges.data[n->producer].desc : "?",
                     ed->desc ? ed->desc : "?");
            return false;
        }
        n->producer = (i32)e;
    }
    return true;
}

i32 graph_find_target(const Graph* g, const char* name) {
    for (u32 i = 0; i < g->target_names.count; i++)
        if (strcmp(g->target_names.data[i], name) == 0) return (i32)g->target_nodes.data[i];
    return -1;
}

// Iterative DFS over edges (an edge depends on the producers of its inputs). 0 = new, 1 = on stack, 2 = done.
bool graph_check(const Graph* g, char* err, u32 cap) {
    const u32 n = g->edges.count;
    u8* state = (u8*)calloc(n ? n : 1, 1);
    u32* stack = (u32*)malloc(sizeof(u32) * (n ? n : 1));
    u32* pos = (u32*)calloc(n ? n : 1, sizeof(u32));    // next dependency index to visit per edge
    if (!state || !stack || !pos) {
        free(state), free(stack), free(pos);
        snprintf(err, cap, "out of memory");
        return false;
    }
    bool ok = true;
    for (u32 start = 0; start < n && ok; start++) {
        if (state[start]) continue;
        u32 sp = 0;
        stack[sp++] = start;
        state[start] = 1;
        while (sp && ok) {
            u32 e = stack[sp - 1];
            const Edge* ed = &g->edges.data[e];
            const u32 total = ed->ins.count + ed->implicit.count + ed->order_only.count;
            if (pos[e] >= total) {
                state[e] = 2;
                sp--;
                continue;
            }
            u32 k = pos[e]++;
            u32 node = k < ed->ins.count ? ed->ins.data[k]
                     : k < ed->ins.count + ed->implicit.count ? ed->implicit.data[k - ed->ins.count]
                     : ed->order_only.data[k - ed->ins.count - ed->implicit.count];
            i32 p = g->nodes.data[node].producer;
            if (p < 0) continue;
            if (state[p] == 1) {
                snprintf(err, cap, "dependency cycle: %s needs %s, which needs it back",
                         ed->desc ? ed->desc : "?", g->edges.data[p].desc ? g->edges.data[p].desc : "?");
                ok = false;
            } else if (state[p] == 0) {
                state[p] = 1;
                stack[sp++] = (u32)p;
            }
        }
    }
    free(state), free(stack), free(pos);
    return ok;
}

static u32 utf8_valid_seq(const u8* p) {
    const u8 b0 = p[0];
    if (b0 >= 0xC2 && b0 <= 0xDF) {
        if ((p[1] & 0xC0) == 0x80) return 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
        if ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
            !(b0 == 0xE0 && p[1] < 0xA0) && !(b0 == 0xED && p[1] >= 0xA0))
            return 3;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
        if ((p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80 &&
            !(b0 == 0xF0 && p[1] < 0x90) && !(b0 == 0xF4 && p[1] >= 0x90))
            return 4;
    }
    return 0;
}

static void json_str(Vec<char>* out, const char* s) {
    vec_append(out, "\"", 1);
    for (const u8* p = (const u8*)s; *p;) {
        const u8 c = *p;
        if (c == '"' || c == '\\') {
            char esc[2] = {'\\', (char)c};
            vec_append(out, esc, 2);
            p++;
        } else if (c < 0x20 || c == 0x7F) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            vec_append_str(out, esc);
            p++;
        } else if (c < 0x80) {
            vec_append(out, (const char*)p, 1);
            p++;
        } else {
            const u32 n = utf8_valid_seq(p);
            if (n) {
                vec_append(out, (const char*)p, n);
                p += n;
            } else {
                vec_append(out, "?", 1);
                p++;
            }
        }
    }
    vec_append(out, "\"", 1);
}

void graph_compdb(const Graph* g, Vec<char>* json) {
    vec_append_str(json, "[\n");
    bool first = true;
    for (u32 i = 0; i < g->edges.count; i++) {
        const Edge* e = &g->edges.data[i];
        if ((e->kind != EDGE_CC && e->kind != EDGE_PCH) || !e->cmdline || !e->source) continue;
        vec_append_str(json, first ? "{\n  \"directory\": " : ",\n{\n  \"directory\": ");
        first = false;
        json_str(json, e->cwd ? e->cwd : "");
        vec_append_str(json, ",\n  \"command\": ");
        json_str(json, e->cmdline);
        vec_append_str(json, ",\n  \"file\": ");
        json_str(json, e->source);
        vec_append_str(json, "\n}");
    }
    vec_append_str(json, "\n]\n");
}

}   // namespace sb
