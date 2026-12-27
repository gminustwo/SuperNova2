// Frames in between. Both games step their world 60 times a second and can't do otherwise; at 90, 120 or 144 frames a
// second the pictures in between are drawn from the game's own draws (tape.c), each again with its matrices part of the
// way from the frame before:
//
// - A draw is the same one as a frame ago when it has the same pipeline, textures and number of vertices; of several the
//   same (particles, coins), the ones nearest to each other.
// - What stands still in the world moves by the camera's step, in view space the same for all of it: the step most draws
//   agree on. A draw without a partner, or one that moved too far to be the same thing, is taken to stand still: it
//   goes with the camera instead of smearing.
// - Particles have no matrix: the game writes their corners in view space itself, each frame anew. Each is put to the
//   nearest of its kind a frame ago; other shapes it writes (Mario's shadow, text) go corner by corner.
// - After a cut there is nothing in between: the new picture is shown for all of its time.
//
// What they draw into are images of their own ("shadows" of the game's targets), so the game finds its targets as it
// left them. The picture shown is up to a frame behind the game's (half of one at 120).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../platform.h"
#include "../hle/skip.h"
#include "../settings.h"
#include "tape.h"

#define MAX_OUT 8          // pictures from one frame of the game's (480 a second)
#define FAR_STEP 300.0f    // units: what moved further in a 60th of a second isn't the same thing
#define FAR_STEP_2D 220.0f

uint64_t renderer_present_count(void);

// ================================================================== rate
int between_rate(void) {  // pictures a second; 60: the game's own frames, nothing in between
    static int forced = -1;
    if (forced < 0) forced = getenv("LARECOMP_FPS") ? atoi(getenv("LARECOMP_FPS")) : 0;
    int r = forced > 0 ? forced : g_settings.frame_rate;
    return r < 60 ? 60 : r > 60 * MAX_OUT ? 60 * MAX_OUT : r;
}
bool between_on(void) { return between_rate() > 60 && game_speed() == 1; }

// ================================================================== a frame's draws
typedef struct { float m[3][4]; } Mtx;
typedef struct {
    uint64_t key;
    uint32_t op;          // the draw's place in the tape
    bool space;           // a perspective projection: in the world, not on the screen
    uint8_t np, nn, nd;   // blocks of position (16 rows of 4), normal (16 of 4) and texture (32 of 4) matrices
    bool light;
    const float *pos[4], *nrm[4], *dtx[4], *lit;  // in the frame's copies
    uint32_t dtx_n, lit_n, nrm_n;                 // floats in a block
    float proj[16];
    int32_t pair;         // its partner in the frame before, -1: none
    // a shape the game writes each frame (its vertex buffer moves): its vertices' positions, and where they came from
    VkBuffer buf;
    VkDeviceSize buf_at;
    uint32_t nv, binding;
    const float *vert, *from;
    uint64_t kind;        // the key without the number of vertices
    bool quads, view;     // four corners to six indices; its matrix is none: corners in view space
} Rec;
typedef struct {
    Rec *r;
    uint32_t n, cap;
    float *copy;          // what its uniform buffers held
    uint32_t used, room;
    bool camera;          // (to this frame from the one before)
    Mtx step, back;       // the camera's step, and undone
    bool cut;
} Frame;
static Frame frames[2];
static int at;  // the current one

// Copies by address: draws share their blocks
#define SEEN 8192
static struct { const uint8_t *p; uint32_t n, off; } seen[SEEN];
static uint32_t seen_list[SEEN], nseen;
static uint32_t copy_block(Frame *f, const uint8_t *p, uint32_t bytes) {
    uint32_t h = (uint32_t)(((uint64_t)(uintptr_t)p * 0x9E3779B97F4A7C15ull) >> 40) & (SEEN - 1);
    while (seen[h].p && (seen[h].p != p || seen[h].n != bytes)) h = (h + 1) & (SEEN - 1);
    if (seen[h].p) return seen[h].off;
    uint32_t off = f->used;
    if (off + bytes / 4 > f->room) {
        f->room = (off + bytes / 4) * 2 + 65536;
        f->copy = realloc(f->copy, f->room * sizeof *f->copy);
        if (!f->copy) FATAL("out of memory\n");
    }
    memcpy(f->copy + off, p, bytes);
    f->used += bytes / 4;
    if (nseen < SEEN / 2) seen[h].p = p, seen[h].n = bytes, seen[h].off = off, seen_list[nseen++] = h;
    return off;
}

// The buffers shapes are written to each frame: those a draw's vertices moved in
static VkBuffer streams[8];
static int nstreams;
static bool is_stream(VkBuffer b) {
    for (int i = 0; i < nstreams; i++) if (streams[i] == b) return true;
    return false;
}

static uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x9E3779B97F4A7C15ull ^ (h >> 29); }

static void read_frame(const Tape *t, Frame *f) {
    f->n = f->used = 0;
    for (uint32_t i = 0; i < nseen; i++) seen[seen_list[i]].p = NULL;
    nseen = 0;
    uint64_t pipe = 0;
    int nsets = 0;
    const SetCopy *set[4] = {0};
    float push[64] = {0};
    uint32_t width = 0;
    const GuestPipe *gp = NULL;
    VkBuffer vbuf[16] = {0}, ibuf = VK_NULL_HANDLE;
    VkDeviceSize vat[16] = {0}, iat = 0;
    bool wide = false;  // (32-bit indices)
    for (uint32_t i = 0; i < t->n; i++) {
        const Op *o = &t->op[i];
        switch (o->kind) {
        case OP_PIPE: {
            const GuestPipe *p = vk_guest_get(pipe = (uint64_t)o->pipe);
            nsets = p ? (int)p->sets : 0, gp = p;
            break;
        }
        case OP_PASS: width = o->pass.bi.renderArea.extent.width; break;
        case OP_VERTS: for (uint32_t k = 0; k < o->verts.n && o->verts.first + k < 16; k++) vbuf[o->verts.first + k] = o->verts.buf[k], vat[o->verts.first + k] = o->verts.at[k]; break;
        case OP_INDEX: ibuf = o->index.buf, iat = o->index.at, wide = o->index.type == VK_INDEX_TYPE_UINT32; break;
        case OP_SETS: for (uint32_t k = 0; k < o->sets.n && o->sets.first + k < 4; k++) set[o->sets.first + k] = tape_set(t, o->sets.set[k]); break;
        case OP_PUSH: if (o->push.at + o->push.n <= sizeof push) memcpy((uint8_t *)push + o->push.at, o->push.data, o->push.n); break;
        case OP_DRAW: case OP_DRAW_INDEXED: {
            if (f->n == f->cap) f->r = realloc(f->r, (f->cap = f->cap ? f->cap * 2 : 1024) * sizeof *f->r);
            if (!f->r) FATAL("out of memory\n");
            Rec *r = &f->r[f->n++];
            memset(r, 0, sizeof *r);
            r->op = i, r->pair = -1;
            uint64_t key = mix(mix(mix(1, pipe), o->draw.count), (uint64_t)width << 8 | o->kind);
            for (int q = 0; q < 4 && q < nsets; q++)
                for (uint32_t k = 0; set[q] && k < set[q]->n; k++)
                    if (set[q]->e[k].type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) key = mix(key, (uint64_t)set[q]->e[k].img.imageView + k);
            r->key = key;
            uint64_t kind = mix(mix(7, pipe), width);
            for (int q = 0; q < 4 && q < nsets; q++)
                for (uint32_t k = 0; set[q] && k < set[q]->n; k++)
                    if (set[q]->e[k].type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) kind = mix(kind, (uint64_t)set[q]->e[k].img.imageView + k);
            r->kind = kind;
            if (gp && gp->position.format == VK_FORMAT_R32G32B32_SFLOAT && gp->position.stride == 12 && gp->position.binding < 16 &&
                o->kind == OP_DRAW_INDEXED && o->draw.instances == 1 && o->draw.count <= 12000) {
                r->binding = gp->position.binding;
                r->buf = vbuf[r->binding], r->buf_at = vat[r->binding] + gp->position.at;
                const uint8_t *ix = is_stream(r->buf) ? tape_ptr(ibuf, iat) : NULL, *v = ix ? tape_ptr(r->buf, r->buf_at) : NULL;
                if (v && o->draw.base == 0) {
                    uint32_t top = 0;
                    if (wide) for (uint32_t k = 0; k < o->draw.count; k++) { uint32_t q = ((const uint32_t *)ix)[o->draw.first + k]; if (q > top) top = q; }
                    else for (uint32_t k = 0; k < o->draw.count; k++) { uint32_t q = ((const uint16_t *)ix)[o->draw.first + k]; if (q > top) top = q; }
                    if (top < 12000) {
                        r->nv = top + 1, r->quads = o->draw.count % 6 == 0 && r->nv == o->draw.count / 6 * 4;
                        r->vert = (const float *)(uintptr_t)(copy_block(f, v, r->nv * 12) + 1ull);
                    }
                }
            }
            memcpy(r->proj, push + 12, sizeof r->proj);
            // (column by column: the last row of a perspective projection is 0 0 -1 0)
            r->space = r->proj[15] == 0 && (r->proj[11] != 0 || r->proj[14] != 0);
            const SetCopy *g = nsets > 3 ? set[3] : NULL;
            for (uint32_t i = 0; g && i < g->n; i++) {
                const SetEntry *e = &g->e[i];
                if (e->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || e->at >= 4) continue;
                const uint8_t *p = tape_ptr(e->buf.buffer, e->buf.offset);
                uint32_t n = e->buf.range > 1024 ? 1024 : (uint32_t)e->buf.range, k = e->at;
                if (!p || n < 64) continue;
                // (an offset for now: the copies may move)
                const float *off = (const float *)(uintptr_t)(copy_block(f, p, n) + 1ull);
                if (e->binding == 0 && n >= 256) r->pos[k] = off, r->np = (uint8_t)(k + 1);
                else if (e->binding == 1) r->nrm[k] = off, r->nn = (uint8_t)(k + 1), r->nrm_n = n / 4;
                else if (e->binding == 2) r->dtx[k] = off, r->nd = (uint8_t)(k + 1), r->dtx_n = n / 4;
                else if (e->binding == 3 && k == 0) r->lit = off, r->light = true, r->lit_n = n / 4;
            }
            break;
        }
        default: break;
        }
    }
#define PLACE(p) if (p) p = f->copy + ((uintptr_t)(p) - 1)
    for (uint32_t i = 0; i < f->n; i++) {
        Rec *r = &f->r[i];
        for (int k = 0; k < 4; k++) { PLACE(r->pos[k]); PLACE(r->nrm[k]); PLACE(r->dtx[k]); }
        PLACE(r->lit);
        PLACE(r->vert);
        if (!r->pos[0]) r->np = 0;
        static const float none[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        r->view = r->np && r->space && !memcmp(r->pos[0], none, sizeof none);
    }
#undef PLACE
}

// ================================================================== matrices
static Mtx first_matrix(const Rec *r) {
    Mtx m;
    memcpy(&m, r->pos[0], sizeof m);
    return m;
}
static bool inverse(const Mtx *a, Mtx *o) {
    const float (*m)[4] = a->m;
    double c00 = (double)m[1][1] * m[2][2] - (double)m[1][2] * m[2][1], c01 = (double)m[1][2] * m[2][0] - (double)m[1][0] * m[2][2],
           c02 = (double)m[1][0] * m[2][1] - (double)m[1][1] * m[2][0];
    double d = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (!(fabs(d) > 1e-12)) return false;
    double i = 1 / d;
    double r[3][3] = {{c00 * i, ((double)m[0][2] * m[2][1] - (double)m[0][1] * m[2][2]) * i, ((double)m[0][1] * m[1][2] - (double)m[0][2] * m[1][1]) * i},
                      {c01 * i, ((double)m[0][0] * m[2][2] - (double)m[0][2] * m[2][0]) * i, ((double)m[0][2] * m[1][0] - (double)m[0][0] * m[1][2]) * i},
                      {c02 * i, ((double)m[0][1] * m[2][0] - (double)m[0][0] * m[2][1]) * i, ((double)m[0][0] * m[1][1] - (double)m[0][1] * m[1][0]) * i}};
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) o->m[y][x] = (float)r[y][x];
        o->m[y][3] = (float)-(r[y][0] * m[0][3] + r[y][1] * m[1][3] + r[y][2] * m[2][3]);
    }
    return true;
}
static Mtx mul(const Mtx *a, const Mtx *b) {
    Mtx o;
    for (int y = 0; y < 3; y++)
        for (int x = 0; x < 4; x++)
            o.m[y][x] = a->m[y][0] * b->m[0][x] + a->m[y][1] * b->m[1][x] + a->m[y][2] * b->m[2][x] + (x == 3 ? a->m[y][3] : 0);
    return o;
}
static void place_by(const Mtx *a, const float p[3], float o[3]) {
    for (int y = 0; y < 3; y++) o[y] = a->m[y][0] * p[0] + a->m[y][1] * p[1] + a->m[y][2] * p[2] + a->m[y][3];
}
static bool alike(const Mtx *a, const Mtx *b) {
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) if (!(fabsf(a->m[y][x] - b->m[y][x]) < 0.0015f)) return false;
        if (!(fabsf(a->m[y][3] - b->m[y][3]) < 1.5f + 0.02f * fabsf(a->m[y][3]))) return false;
    }
    return true;
}

// The camera's step: what most of the paired draws moved by
static void find_camera(Frame *f, const Frame *was) {
    static Mtx step[512];
    static uint32_t votes[512];
    uint32_t n = 0;
    const float *last = NULL;
    for (uint32_t i = 0; i < f->n && n < 512; i++) {
        const Rec *r = &f->r[i];
        if (r->pair < 0 || !r->space || !r->np || !was->r[r->pair].np || r->pos[0] == last) continue;
        last = r->pos[0];
        Mtx a = first_matrix(&was->r[r->pair]), b = first_matrix(r), ia;
        if (!inverse(&a, &ia)) continue;
        step[n] = mul(&b, &ia);
        votes[n++] = 0;
    }
    uint32_t best = 0;
    for (uint32_t i = 0; i < n; i++) {
        for (uint32_t k = 0; k < n; k++) votes[i] += alike(&step[i], &step[k]);
        if (votes[i] > votes[best]) best = i;
    }
    f->camera = n && votes[best] >= 3 && votes[best] * 8 >= n && inverse(&step[best], &f->back);
    if (f->camera) f->step = step[best];
    // a cut: the camera turned or moved as it doesn't in a 60th of a second, or no more than a few draws are the same
    uint32_t space = 0, paired = 0;
    for (uint32_t i = 0; i < f->n; i++) space += f->r[i].space, paired += f->r[i].space && f->r[i].pair >= 0;
    f->cut = space > 12 && paired * 3 < space;
    if (f->camera) {
        const Mtx *m = &f->step;
        float turn = (m->m[0][0] + m->m[1][1] + m->m[2][2] - 1) / 2;  // its angle's cosine
        float move = sqrtf(m->m[0][3] * m->m[0][3] + m->m[1][3] * m->m[1][3] + m->m[2][3] * m->m[2][3]);
        // (turned, the translation is also what the far world swings by: measured where the camera is)
        if (turn < 0.94f || move > 2500) f->cut = true;
    }
}

// ================================================================== pairs
#define GROUPS 4096
static struct { uint64_t key; uint32_t stamp, first, n; } group[GROUPS];
static uint32_t *next_same, next_cap, stamp;

static float apart(const Frame *f, const Rec *b, const Rec *a) {
    if (!b->np || !a->np) return 0;
    Mtx mb = first_matrix(b), ma = first_matrix(a);
    float p[3] = {ma.m[0][3], ma.m[1][3], ma.m[2][3]}, q[3];
    if (b->space && f->camera) place_by(&f->step, p, q);
    else memcpy(q, p, sizeof q);
    float dx = mb.m[0][3] - q[0], dy = mb.m[1][3] - q[1], dz = mb.m[2][3] - q[2], other = 0;
    if (b->np > 2 && a->np > 2 && b->pos[2] && a->pos[2])  // (its texture's matrix: rows 32 on)
        for (int i = 0; i < 12; i++) other += fminf(fabsf(b->pos[2][i] - a->pos[2][i]), 1);
    // 2D: its size and turn too. Layouts stack panes of one look on one spot (a file's ring over its plate: Galaxy 2's
    // file select); with the same place they were told apart by the order alone, and a pane more before them swapped
    // them - each drawn halfway to the other's size and texture, the rings gone in that picture (2026-12-14)
    if (!b->space)
        for (int y = 0; y < 3; y++) for (int x = 0; x < 3; x++) other += fminf(fabsf(mb.m[y][x] - ma.m[y][x]), 1) * 2;
    return sqrtf(dx * dx + dy * dy + dz * dz) + other * 4;
}

static uint32_t group_of(uint64_t key) {
    uint32_t h = (uint32_t)(key >> 40) & (GROUPS - 1);
    while (group[h].stamp == stamp && group[h].key != key) h = (h + 1) & (GROUPS - 1);
    return h;
}
// nearest: with the camera's step known, the ones of several the same are put to their nearest
static void find_pairs(Frame *f, const Frame *was, bool nearest) {
    static uint32_t *bs, bcap;
    if (was->n > next_cap) next_same = realloc(next_same, (next_cap = was->n + 1024) * sizeof *next_same);
    if (f->n > bcap) bs = realloc(bs, (bcap = f->n + 1024) * sizeof *bs);
    if ((was->n && !next_same) || (f->n && !bs)) FATAL("out of memory\n");
    stamp++;
    for (uint32_t i = was->n; i-- > 0;) {  // (each key's list in order)
        uint32_t h = group_of(was->r[i].key);
        if (group[h].stamp != stamp) group[h].stamp = stamp, group[h].key = was->r[i].key, group[h].n = 0, group[h].first = UINT32_MAX;
        next_same[i] = group[h].first;
        group[h].first = i, group[h].n++;
    }
    if (!nearest) {
        for (uint32_t i = 0; i < f->n; i++) {
            Rec *r = &f->r[i];
            uint32_t h = group_of(r->key);
            r->pair = -1;
            if (group[h].stamp != stamp || group[h].first == UINT32_MAX) continue;
            r->pair = (int32_t)group[h].first;
            group[h].first = next_same[group[h].first];
        }
        return;
    }
    // Lists that don't line up (a particle gone or new): each of ours to the nearest not taken, looking a little around
    // its place in the order
    static uint8_t *taken;
    static uint32_t tcap;
    if (was->n > tcap) taken = realloc(taken, tcap = was->n + 1024);
    if (was->n && !taken) FATAL("out of memory\n");
    memset(taken, 0, was->n);
    for (uint32_t i = 0; i < f->n; i++) {
        Rec *r = &f->r[i];
        uint32_t h = group_of(r->key);
        r->pair = -1;
        if (group[h].stamp != stamp) continue;
        float best = 1e30f;
        uint32_t tries = 0;
        for (uint32_t k = group[h].first; k != UINT32_MAX && tries < 24; k = next_same[k]) {
            if (taken[k]) continue;
            float d = apart(f, r, &was->r[k]) + fabsf((float)k - (float)i) * 0.01f;
            if (d < best) best = d, r->pair = (int32_t)k;
            tries++;
            if (group[h].n == 1) break;
        }
        if (r->pair >= 0 && best > (r->space ? FAR_STEP : FAR_STEP_2D) && group[h].n > 1) r->pair = -1;
        if (r->pair >= 0) {
            taken[r->pair] = 1;
            while (group[h].first != UINT32_MAX && taken[group[h].first]) group[h].first = next_same[group[h].first];
        }
    }
}

// ================================================================== shapes written each frame
static float *space_for(Frame *f, uint32_t floats, uint32_t *off) {
    if (f->used + floats > f->room) return NULL;  // (the copies must not move any more: room is made ahead)
    *off = f->used;
    f->used += floats;
    return f->copy + *off;
}
typedef struct { const float *v; float c[3]; uint32_t next; bool taken; } Quad;
static Quad *quads;
static uint32_t nquads, quad_cap;
static void middle(const float *v, float c[3]) { for (int k = 0; k < 3; k++) c[k] = (v[k] + v[3 + k] + v[6 + k] + v[9 + k]) * 0.25f; }

// (one that's suddenly another size is another: an effect begun again, small and bright where the last had grown and gone)
static bool sizes_go(float a, float b) { return fabsf(a - b) < 6 || (a < b * 1.35f && b < a * 1.35f); }
static float span(const float *v, uint32_t n) {  // across a shape
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (uint32_t i = 0; i < n; i++) for (int k = 0; k < 3; k++) lo[k] = fminf(lo[k], v[i * 3 + k]), hi[k] = fmaxf(hi[k], v[i * 3 + k]);
    float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
    return sqrtf(x * x + y * y + z * z);
}
static float across(const float *v) {
    float dx = v[0] - v[6], dy = v[1] - v[7], dz = v[2] - v[8];
    return sqrtf(dx * dx + dy * dy + dz * dz);
}
static void trace_shapes(Frame *f, const Frame *was) {
    // (which buffers they are in: the next frame's are copied)
    for (uint32_t i = 0; i < f->n; i++) {
        const Rec *r = &f->r[i], *a = r->pair >= 0 ? &was->r[r->pair] : NULL;
        if (a && r->buf && r->buf == a->buf && r->buf_at != a->buf_at && !is_stream(r->buf) && nstreams < 8) streams[nstreams++] = r->buf;
    }
    if (f->cut) return;
    // the particles of a frame ago, by kind, in order
    stamp++;
    nquads = 0;
    for (uint32_t i = was->n; i-- > 0;) {
        const Rec *r = &was->r[i];
        if (!r->vert || !r->quads || !r->view) continue;
        uint32_t h = group_of(r->kind);
        if (group[h].stamp != stamp) group[h].stamp = stamp, group[h].key = r->kind, group[h].first = UINT32_MAX, group[h].n = 0;
        for (uint32_t q = r->nv / 4; q-- > 0;) {
            if (nquads == quad_cap) quads = realloc(quads, (quad_cap = quad_cap * 2 + 1024) * sizeof *quads);
            if (!quads) FATAL("out of memory\n");
            Quad *n = &quads[nquads];
            n->v = r->vert + q * 12, n->next = group[h].first, n->taken = false;
            middle(n->v, n->c);
            group[h].first = nquads++, group[h].n++;
        }
    }
    for (uint32_t i = 0; i < f->n; i++) {
        Rec *r = &f->r[i];
        const Rec *a = r->pair >= 0 ? &was->r[r->pair] : NULL;
        if (!r->vert) continue;
        uint32_t off;
        if (r->view && r->quads && f->camera) {
            float *to = space_for(f, r->nv * 3, &off);
            if (!to) return;
            uint32_t h = group_of(r->kind);
            bool any = group[h].stamp == stamp;
            for (uint32_t q = 0; q < r->nv / 4; q++) {
                const float *v = r->vert + q * 12;
                float c[3], back[3], best = 1e30f;
                middle(v, c);
                place_by(&f->back, c, back);  // (where it would have been, standing still)
                float size = across(v);
                uint32_t found = UINT32_MAX, tries = 0;
                for (uint32_t k = any ? group[h].first : UINT32_MAX; k != UINT32_MAX && tries < 40; k = quads[k].next) {
                    if (quads[k].taken) continue;
                    float x = quads[k].c[0] - back[0], y = quads[k].c[1] - back[1], z = quads[k].c[2] - back[2], d = x * x + y * y + z * z;
                    if (d < best && sizes_go(across(quads[k].v), size)) best = d, found = k;
                    tries++;
                }
                float limit = 60 + size * 0.5f;
                if (found != UINT32_MAX && best < limit * limit) {
                    memcpy(to + q * 12, quads[found].v, 48);
                    quads[found].taken = true;
                    while (group[h].first != UINT32_MAX && quads[group[h].first].taken) group[h].first = quads[group[h].first].next;
                } else for (int k = 0; k < 4; k++) place_by(&f->back, v + k * 3, to + q * 12 + k * 3);
            }
            r->from = to;
        } else if (a && a->vert && a->nv == r->nv && a->view == r->view && (!r->view || f->camera)) {
            float limit = r->space ? 120 : 60, most = 0;
            for (uint32_t k = 0; k < r->nv; k++) {
                float p[3], q[3] = {a->vert[k * 3], a->vert[k * 3 + 1], a->vert[k * 3 + 2]};
                if (r->view) place_by(&f->step, q, p);
                else memcpy(p, q, sizeof p);
                float x = r->vert[k * 3] - p[0], y = r->vert[k * 3 + 1] - p[1], z = r->vert[k * 3 + 2] - p[2], d = x * x + y * y + z * z;
                if (!(d <= most)) most = d;
            }
            if (most < limit * limit && sizes_go(span(a->vert, a->nv), span(r->vert, r->nv))) r->from = a->vert;  // (was's copies stay until the frame after this)
        }
    }
}

// ================================================================== in between
static float mixf(float a, float b, float t) { return a + (b - a) * t; }

// a -> b, t of the way: its axes turn (not just shrink through the middle), its place goes straight
static Mtx between(const Mtx *a, const Mtx *b, float t) {
    Mtx o;
    bool turned = false;
    for (int x = 0; x < 3; x++) {
        float la = sqrtf(a->m[0][x] * a->m[0][x] + a->m[1][x] * a->m[1][x] + a->m[2][x] * a->m[2][x]);
        float lb = sqrtf(b->m[0][x] * b->m[0][x] + b->m[1][x] * b->m[1][x] + b->m[2][x] * b->m[2][x]);
        float c[3], dot = 0;
        for (int y = 0; y < 3; y++) c[y] = mixf(a->m[y][x], b->m[y][x], t), dot += a->m[y][x] * b->m[y][x];
        if (la > 1e-9f && lb > 1e-9f && dot < 0.35f * la * lb) turned = true;
        float l = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]), want = mixf(la, lb, t);
        for (int y = 0; y < 3; y++) o.m[y][x] = l > 1e-9f ? c[y] * want / l : c[y];
    }
    if (turned)  // (70 degrees and more in a 60th of a second: which way can't be told)
        for (int x = 0; x < 3; x++) for (int y = 0; y < 3; y++) o.m[y][x] = b->m[y][x];
    for (int y = 0; y < 3; y++) o.m[y][3] = mixf(a->m[y][3], b->m[y][3], t);
    return o;
}

// Uniform data for the replays, in a ring the GPU reads
#define RING_SIZE (48u << 20)
static VkHostBuf ring;
static uint32_t ring_at;
static float *ring_take(uint32_t bytes, VkDescriptorBufferInfo *bi) {
    uint32_t align = (uint32_t)g_vk.props.limits.minUniformBufferOffsetAlignment;
    if (align < 16) align = 16;
    ring_at = (ring_at + align - 1) / align * align;
    if (ring_at + bytes > RING_SIZE) ring_at = 0;
    float *p = (float *)((uint8_t *)ring.ptr + ring_at);
    *bi = (VkDescriptorBufferInfo){ring.buf, ring_at, bytes};
    ring_at += bytes;
    return p;
}

// A draw's matrices t of the way to this frame; out: where they are, as the game's descriptors have them
typedef struct { VkDescriptorBufferInfo pos[4], nrm[4], dtx[4], lit; } Blocks;
static void matrices(const Frame *f, const Frame *was, const Rec *r, float t, Blocks *out) {
    const Rec *a = r->pair >= 0 ? &was->r[r->pair] : NULL;
    if (a && (a->np < r->np || a->nn < r->nn || a->nd < r->nd)) a = NULL;
    float row[64][4], now[64][4], old[64][4];
    uint32_t rows = r->np * 16u;
    for (int k = 0; k < r->np; k++) {
        if (!r->pos[k]) { memset(now + k * 16, 0, 256), memset(old + k * 16, 0, 256); continue; }
        memcpy(now + k * 16, r->pos[k], 256);
        memcpy(old + k * 16, a && a->pos[k] ? a->pos[k] : r->pos[k], 256);
    }
    memcpy(row, now, rows * 16);
    bool still = false;  // taken to stand still in the world: its normals go with the camera
    for (uint32_t m = 0; m < 10 && m * 3 + 2 < rows; m++) {
        Mtx n, o, b;
        memcpy(&n, now[m * 3], sizeof n);
        memcpy(&o, old[m * 3], sizeof o);
        if (r->view && r->from) break;  // (its corners carry the motion)
        bool follow = !a || r->view;
        if (!follow) {
            float p[3] = {o.m[0][3], o.m[1][3], o.m[2][3]}, q[3];
            if (r->space && f->camera) place_by(&f->step, p, q);
            else memcpy(q, p, sizeof q);
            float dx = n.m[0][3] - q[0], dy = n.m[1][3] - q[1], dz = n.m[2][3] - q[2];
            follow = !(sqrtf(dx * dx + dy * dy + dz * dz) < (r->space ? FAR_STEP : FAR_STEP_2D));
            float so = 0, sn = 0;  // (and an effect's, half as large again or more in a frame)
            for (int y = 0; y < 3; y++) so += o.m[y][0] * o.m[y][0], sn += n.m[y][0] * n.m[y][0];
            follow |= so > sn * 2.25f || sn > so * 2.25f;
        }
        if (follow) {
            if (!r->space || !f->camera) continue;  // (as it is now)
            o = mul(&f->back, &n);
            if (!m) still = true;
        }
        b = between(&o, &n, t);
        memcpy(row[m * 3], &b, sizeof b);
    }
    if (a)  // texture matrices: straight, but for one that wraps around
        for (uint32_t m = 30; m + 2 < rows && m < 60; m += 3) {
            bool wraps = false;
            for (int y = 0; y < 3; y++) wraps |= !(fabsf(now[m + (uint32_t)y][3] - old[m + (uint32_t)y][3]) < 0.4f + 0.2f * fabsf(now[m + (uint32_t)y][3]));
            for (int y = 0; y < 3 && !wraps; y++) for (int x = 0; x < 4; x++) row[m + (uint32_t)y][x] = mixf(old[m + (uint32_t)y][x], now[m + (uint32_t)y][x], t);
        }
    for (int k = 0; k < r->np; k++) memcpy(ring_take(256, &out->pos[k]), row + k * 16, 256);
    for (int k = 0; k < r->nn; k++) {
        float *p = ring_take(r->nrm_n * 4, &out->nrm[k]);
        const float *n = r->nrm[k], *o = a && !still ? a->nrm[k] : NULL;
        if (!n) { memset(p, 0, r->nrm_n * 4); continue; }
        if (o) for (uint32_t i = 0; i < r->nrm_n; i++) p[i] = mixf(o[i], n[i], t);
        else memcpy(p, n, r->nrm_n * 4);
    }
    for (int k = 0; k < r->nd; k++) {
        float *p = ring_take(r->dtx_n * 4, &out->dtx[k]);
        const float *n = r->dtx[k], *o = a ? a->dtx[k] : NULL;
        if (!n) { memset(p, 0, r->dtx_n * 4); continue; }
        memcpy(p, n, r->dtx_n * 4);
        for (uint32_t i = 0; o && i + 3 < r->dtx_n; i += 4)
            if (fabsf(n[i + 3] - o[i + 3]) < 0.4f) for (int x = 0; x < 4; x++) p[i + (uint32_t)x] = mixf(o[i + (uint32_t)x], n[i + (uint32_t)x], t);
    }
    if (r->light) {  // eight lights of 80 bytes: color, two sets of coefficients, where it is (48), which way (64)
        float *p = ring_take(r->lit_n * 4, &out->lit);
        memcpy(p, r->lit, r->lit_n * 4);
        if (a && a->light && a->lit_n == r->lit_n && r->lit_n >= 160)
            for (int l = 0; l < 8; l++)
                for (int i = 12; i < 20; i++) {
                    float o = a->lit[l * 20 + i], n = r->lit[l * 20 + i];
                    if (fabsf(n - o) < 2000) p[l * 20 + i] = mixf(o, n, t);
                }
    }
}

// ================================================================== drawing it again
// A target's shadow: the image the replays draw into (the size of its twin: scale.c)
static uint32_t replay;  // the replay's number
static VkImage main_image(const GuestImage *g) { return g->twin ? g->twin : g->img; }
static VkImageAspectFlags aspect(VkFormat f) {
    return f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
           : f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}
static void copy_image(VkCommandBuffer cb, VkImage from, VkImage to, VkFormat f, uint32_t w, uint32_t h) {
    VkImageCopy r = {.srcSubresource = {aspect(f), 0, 0, 1}, .dstSubresource = {aspect(f), 0, 0, 1}, .extent = {w, h, 1}};
    vkCmdCopyImage(cb, from, VK_IMAGE_LAYOUT_GENERAL, to, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
}
typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; VkFramebuffer fb; uint64_t frame; } Gone;
static Gone *gone;
static uint32_t ngone, gone_cap;
static pthread_mutex_t gone_lock = PTHREAD_MUTEX_INITIALIZER;
uint64_t renderer_present_count(void);
static void drop(VkImage img, VkDeviceMemory mem, VkImageView view, VkFramebuffer fb) {
    if (!img && !view && !fb) return;
    pthread_mutex_lock(&gone_lock);
    if (ngone == gone_cap) gone = realloc(gone, (gone_cap = gone_cap ? gone_cap * 2 : 64) * sizeof *gone);
    if (!gone) FATAL("out of memory\n");
    gone[ngone++] = (Gone){img, mem, view, fb, renderer_present_count()};
    pthread_mutex_unlock(&gone_lock);
}
// What the game is done with, the pictures in between may still be drawing with: gone a few frames later
void between_late(VkImage img, VkImageView view, VkFramebuffer fb) { drop(img, VK_NULL_HANDLE, view, fb); }
void between_late_image(VkImage img, VkDeviceMemory mem) { drop(img, mem, VK_NULL_HANDLE, VK_NULL_HANDLE); }
void between_sweep(void) {
    pthread_mutex_lock(&gone_lock);
    for (uint32_t i = 0; i < ngone;) {
        Gone *g = &gone[i];
        if (renderer_present_count() < g->frame + 8) { i++; continue; }
        if (g->fb) vkDestroyFramebuffer(g_vk.dev, g->fb, NULL);
        if (g->view) vkDestroyImageView(g_vk.dev, g->view, NULL);
        if (g->img) vkDestroyImage(g_vk.dev, g->img, NULL);
        if (g->mem) vkFreeMemory(g_vk.dev, g->mem, NULL);
        *g = gone[--ngone];
    }
    pthread_mutex_unlock(&gone_lock);
}
static bool just_gone(VkImageView view) {  // (this frame may have been drawn with it)
    bool is = false;
    pthread_mutex_lock(&gone_lock);
    for (uint32_t i = 0; i < ngone && !is; i++) is = gone[i].view == view && renderer_present_count() < gone[i].frame + 3;
    pthread_mutex_unlock(&gone_lock);
    return is;
}
void between_image_gone(GuestImage *g) { drop(g->shadow, g->shadow_mem, VK_NULL_HANDLE, VK_NULL_HANDLE), g->shadow = VK_NULL_HANDLE; }
void between_view_gone(GuestView *v) { drop(VK_NULL_HANDLE, VK_NULL_HANDLE, v->shadow, VK_NULL_HANDLE); }
void between_framebuffer_gone(GuestFb *f) { drop(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, f->shadow); }

static VkImage image_new(VkFormat format, VkImageUsageFlags usage, uint32_t w, uint32_t h, VkDeviceMemory *mem) {
    bool depth = aspect(format) != VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = format,
                            .flags = depth ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = usage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    VkImage img;
    VK_CHECK(vkCreateImage(g_vk.dev, &ii, NULL, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_vk.dev, img, &mr);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                               .memoryTypeIndex = vk_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0)};
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = vk_mem_type(mr.memoryTypeBits, 0, 0);
    vk_guest_image_made(img, format);
    VK_CHECK(vkAllocateMemory(g_vk.dev, &ai, NULL, mem));
    VK_CHECK(vkBindImageMemory(g_vk.dev, img, *mem, 0));
    vk_guest_image_bound(img);  // (into GENERAL before the next submission)
    return img;
}
// Made, or made again at the twin's size; a new one starts as the game's own
static void shadow_ready(VkCommandBuffer cb, GuestImage *g) {
    uint32_t w = g->twin ? g->tw : g->w, h = g->twin ? g->th : g->h;
    if (g->shadow && g->sw == w && g->sh == h) return;
    between_image_gone(g);
    g->shadow = image_new(g->format, g->usage, w, h, &g->shadow_mem);
    g->sw = w, g->sh = h;
    copy_image(cb, main_image(g), g->shadow, g->format, w, h);
    vk_full_barrier(cb);
}
static VkImageView shadow_view(GuestView *v) {
    if (v->shadow && v->shadow_of == v->img->shadow) return v->shadow;
    between_view_gone(v);
    VkImageViewCreateInfo ci = v->ci;
    ci.pNext = NULL, ci.image = v->img->shadow;
    ci.subresourceRange.baseMipLevel = 0, ci.subresourceRange.levelCount = 1;
    ci.subresourceRange.baseArrayLayer = 0, ci.subresourceRange.layerCount = 1;
    VK_CHECK(vkCreateImageView(g_vk.dev, &ci, NULL, &v->shadow));
    v->shadow_of = v->img->shadow;
    return v->shadow;
}
static VkFramebuffer shadow_framebuffer(VkCommandBuffer cb, GuestFb *f, float *kx, float *ky) {
    VkImageView at_[4];
    bool same = f->shadow != VK_NULL_HANDLE;
    for (uint32_t i = 0; i < f->n && i < 4; i++) {
        if (!f->view[i] || !f->view[i]->img) return VK_NULL_HANDLE;
        shadow_ready(cb, f->view[i]->img);
        f->view[i]->img->drawn = replay;
        at_[i] = shadow_view(f->view[i]);
        same &= at_[i] == f->shadow_view[i];
    }
    const GuestImage *g = f->view[0]->img;
    if (!same) {
        between_framebuffer_gone(f);
        VkFramebufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = f->pass, .attachmentCount = f->n,
                                      .pAttachments = at_, .width = g->sw, .height = g->sh, .layers = 1};
        VK_CHECK(vkCreateFramebuffer(g_vk.dev, &ci, NULL, &f->shadow));
        memcpy(f->shadow_view, at_, sizeof at_);
    }
    *kx = (float)g->sw / (float)f->w, *ky = (float)g->sh / (float)f->h;
    return f->shadow;
}

#define SLOTS 3
typedef struct {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    bool busy;
    VkDescriptorPool *sets;
    uint32_t nsets, cur;
} Replayer;
static Replayer slots[SLOTS];
static int slot;

static VkDescriptorSet set_new(Replayer *s, VkDescriptorSetLayout layout) {
    for (;;) {
        if (s->cur == s->nsets) {
            VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192},
                                          {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024}};
            VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1024, .poolSizeCount = 3, .pPoolSizes = ps};
            s->sets = realloc(s->sets, (s->nsets + 1) * sizeof *s->sets);
            if (!s->sets) FATAL("out of memory\n");
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &pi, NULL, &s->sets[s->nsets++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->sets[s->cur],
                                          .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet d;
        if (vkAllocateDescriptorSets(g_vk.dev, &ai, &d) == VK_SUCCESS) return d;
        s->cur++;
    }
}

// Whether a set's picture is still there. Most sets start as a copy of the one before, so where the shader doesn't look they
// may name one of the stage before, destroyed since: no matter to the game, but a set written anew with that stopped NVIDIA's
// driver (vkUpdateDescriptorSets, reading 0x1c8 or 0x2c8: SuperNova2 issue 14, above 60 pictures a second)
static bool entry_lives(const SetEntry *e) {
    if (e->type > VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || !e->img.imageView) return true;
    return vk_guest_get((uint64_t)e->img.imageView) || just_gone(e->img.imageView);
}
static const SetEntry *entry_in_place(const SetCopy *g, const SetEntry *e) {  // another of the set's, or none
    static uint32_t said;
    if (said++ < 3) LOG("[between] a set names a picture that's gone (binding %u, %u): another in its place\n", e->binding, e->at);
    for (uint32_t i = 0; i < g->n; i++)
        if (g->e[i].type == e->type && g->e[i].img.imageView && entry_lives(&g->e[i])) return &g->e[i];
    return NULL;
}

// One picture: the tape again, its draws t of the way. out: an image of the window's picture's size, or nothing drawn
static GuestImage *play(Replayer *s, const Tape *t, const Frame *f, const Frame *was, float part) {
    VkCommandBuffer cb = s->cb;
    GuestImage *shown = NULL;
    replay++;
    const SetCopy *want[4] = {0}, *have[4] = {0};  // (the game's, and which of them is bound as it is)
    const GuestPipe *pipe = NULL;
    float kx = 1, ky = 1;
    bool in = false, vp_new = false, sc_new = false, vp_set = false, sc_set = false, movie = false;
    VkViewport vp = {0};
    VkRect2D sc = {0};
    uint32_t rec = 0;
    VkBuffer vbuf[16] = {0};
    VkDeviceSize vat[16] = {0};
    for (uint32_t i = 0; i < t->n; i++) {
        const Op *o = &t->op[i];
        switch (o->kind) {
        case OP_PASS: {
            GuestFb *fb = vk_guest_get((uint64_t)o->pass.bi.framebuffer);
            VkFramebuffer to = fb ? shadow_framebuffer(cb, fb, &kx, &ky) : VK_NULL_HANDLE;
            if (!to) { in = false; break; }
            shown = fb->view[0]->img;
            VkRenderPassBeginInfo bi = o->pass.bi;
            bi.framebuffer = to, bi.pClearValues = o->pass.clear;
            bi.renderArea = vk_scaled_rect(bi.renderArea, kx, ky);
            vkCmdBeginRenderPass(cb, &bi, VK_SUBPASS_CONTENTS_INLINE);
            in = true, vp_new = vp_set, sc_new = sc_set;
            break;
        }
        case OP_END:
            if (in) vkCmdEndRenderPass(cb), vk_full_barrier(cb);
            in = false;
            break;
        case OP_PIPE: vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, o->pipe), pipe = vk_guest_get((uint64_t)o->pipe); break;
        case OP_SETS:
            for (uint32_t k = 0; k < o->sets.n && o->sets.first + k < 4; k++) {
                uint32_t q = o->sets.first + k;
                want[q] = tape_set(t, o->sets.set[k]), have[q] = NULL;
            }
            break;
        case OP_VERTS:
            vkCmdBindVertexBuffers(cb, o->verts.first, o->verts.n, o->verts.buf, o->verts.at);
            for (uint32_t k = 0; k < o->verts.n && o->verts.first + k < 16; k++) vbuf[o->verts.first + k] = o->verts.buf[k], vat[o->verts.first + k] = o->verts.at[k];
            break;
        case OP_INDEX: vkCmdBindIndexBuffer(cb, o->index.buf, o->index.at, o->index.type); break;
        case OP_PUSH: vkCmdPushConstants(cb, o->push.layout, o->push.stages, o->push.at, o->push.n, o->push.data); break;
        case OP_VIEW: vp = o->view, vp_set = vp_new = true; break;
        case OP_SCISSOR: sc = o->scissor, sc_set = sc_new = true; break;
        case OP_DRAW: case OP_DRAW_INDEXED: {
            const Rec *r = &f->r[rec++];
            if (!in || !pipe) break;
            {   // (test) LARECOMP_BETWEEN_SKIP=<draw>,...: those draws left out of the pictures in between
                static char skip[256];
                static int once = -1;
                if (once < 0) { const char *e = getenv("LARECOMP_BETWEEN_SKIP"); once = e != NULL; if (e) snprintf(skip, sizeof skip, ",%s,", e); }
                if (once) {
                    char me[16];
                    snprintf(me, sizeof me, ",%u,", rec - 1);
                    if (strstr(skip, me)) break;
                }
            }
            bool film = pipe->sets > 1 && want[1] && want[1]->movie;
            if (film != movie) movie = film, vp_new = true;
            if (vp_new) {
                VkViewport v = movie ? tape_movie_view(vp) : vp;
                v = (VkViewport){v.x * kx, v.y * ky, v.width * kx, v.height * ky, v.minDepth, v.maxDepth};
                vkCmdSetViewport(cb, 0, 1, &v), vp_new = false;
                if (movie) tape_movie_sides(cb, (VkViewport){vp.x * kx, vp.y * ky, vp.width * kx, vp.height * ky, 0, 1}, v);
            }
            if (sc_new) {
                VkRect2D v = vk_scaled_rect(sc, kx, ky);
                vkCmdSetScissor(cb, 0, 1, &v), sc_new = false;
            }
            Blocks bl;
            for (uint32_t k = 0; k < 4 && k < pipe->sets; k++) {
                const SetCopy *g = want[k];
                bool mats = k == 3 && r->np;
                if (!g || (have[k] == g && !mats)) continue;
                if (mats) matrices(f, was, r, part, &bl);
                VkDescriptorSet d = set_new(s, g->layout);
                VkWriteDescriptorSet w[SET_BINDINGS * SET_COUNT];
                VkDescriptorImageInfo img[SET_BINDINGS * SET_COUNT];
                uint32_t nw = 0;
                for (uint32_t x = 0; x < g->n; x++) {
                    const SetEntry *e = &g->e[x], *in_place = entry_lives(e) ? e : entry_in_place(g, e);
                    if (!in_place) continue;
                    const uint32_t q = nw++;
                    w[q] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = d, .dstBinding = e->binding,
                                                  .dstArrayElement = e->at, .descriptorCount = 1, .descriptorType = e->type};
                    if (e->type <= VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
                        img[q] = in_place->img;
                        img[q].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                        GuestView *v = img[q].imageView ? vk_guest_get((uint64_t)img[q].imageView) : NULL;
                        if (v && v->img && v->img->shadow && v->img->drawn == replay) img[q].imageView = shadow_view(v);
                        else if (v) img[q].imageView = vk_scale_view(img[q].imageView);
                        w[q].pImageInfo = &img[q];
                        continue;
                    }
                    w[q].pBufferInfo = &e->buf;
                    if (!mats || e->at >= 4) continue;
                    if (e->binding == 0 && e->at < r->np) w[q].pBufferInfo = &bl.pos[e->at];
                    else if (e->binding == 1 && e->at < r->nn) w[q].pBufferInfo = &bl.nrm[e->at];
                    else if (e->binding == 2 && e->at < r->nd) w[q].pBufferInfo = &bl.dtx[e->at];
                    else if (e->binding == 3 && r->light) w[q].pBufferInfo = &bl.lit;
                }
                vkUpdateDescriptorSets(g_vk.dev, nw, w, 0, NULL);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe->layout, k, 1, &d, 0, NULL);
                have[k] = g;
            }
            if (r->from) {  // its corners, part of the way
                VkDescriptorBufferInfo bi;
                float *p = ring_take(r->nv * 12, &bi);
                for (uint32_t k = 0; k < r->nv * 3; k++) p[k] = mixf(r->from[k], r->vert[k], part);
                vkCmdBindVertexBuffers(cb, r->binding, 1, &bi.buffer, &bi.offset);
            }
            if (o->kind == OP_DRAW) vkCmdDraw(cb, o->draw.count, o->draw.instances, o->draw.first, o->draw.first_instance);
            else vkCmdDrawIndexed(cb, o->draw.count, o->draw.instances, o->draw.first, o->draw.base, o->draw.first_instance);
            if (r->from) vkCmdBindVertexBuffers(cb, r->binding, 1, &vbuf[r->binding], &vat[r->binding]);
            break;
        }
        case OP_COPY: {  // (a texture filled, a pixel read back: done already. Between targets: not seen yet)
            GuestImage *a = vk_guest_get((uint64_t)o->copy.from), *b = vk_guest_get((uint64_t)o->copy.to);
            static _Atomic int once;
            if (a && b && !a->linear && !b->linear && a->drawn == replay && !once++) LOG("[between] a target copied to another isn't followed\n");
            break;
        }
        case OP_BARRIER: break;
        }
    }
    if (in) vkCmdEndRenderPass(cb), vk_full_barrier(cb);
    return shown;
}

// ================================================================== the pictures
typedef struct { VkImage img; VkDeviceMemory mem; VkImageView view; uint32_t w, h; VkFormat format; } Picture;
#define PICTURES 24
static Picture pictures[PICTURES];
static int next_picture;

VkImageView between_picture(int i) { return pictures[i].view; }

// The frame the game has finished (present: guest.c), and which moments on the way to it are to be shown. Draws them;
// out[i]: their pictures (between_picture), -1 for the game's own frame
void between_frame(const Tape *t, VkFormat shown_format, const float *part, int n, int *out) {
    static uint64_t counted, t_read, t_play;
    uint64_t t0 = plat_now_ns();
    if (!ring.ptr) ring = vk_host_buffer(RING_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false);
    Frame *f = &frames[at ^= 1], *was = &frames[at ^ 1];
    if (f->room < was->used * 2 + 400000) {  // (room for trace_shapes too)
        f->room = was->used * 3 + 800000;
        f->copy = realloc(f->copy, f->room * sizeof *f->copy);
        if (!f->copy) FATAL("out of memory\n");
    }
    read_frame(t, f);
    f->camera = false;
    find_pairs(f, was, false);
    find_camera(f, was);
    if (!f->cut) find_pairs(f, was, true);
    trace_shapes(f, was);
    {   // (debug) LARECOMP_LOG_BETWEEN=<frame>: that frame's draws and what they were paired with
        static int64_t want = -2;
        if (want == -2) want = getenv("LARECOMP_LOG_BETWEEN") ? atoll(getenv("LARECOMP_LOG_BETWEEN")) : -1;
        uint64_t no = renderer_present_count() + 1;
        if (want >= 0 && f->cut) LOG("[between] frame %llu: a cut (%u draws, camera %d: turned %.3f, moved %.0f)\n", (unsigned long long)no, f->n, f->camera,
                                     (f->step.m[0][0] + f->step.m[1][1] + f->step.m[2][2] - 1) / 2,
                                     sqrtf(f->step.m[0][3] * f->step.m[0][3] + f->step.m[1][3] * f->step.m[1][3] + f->step.m[2][3] * f->step.m[2][3]));
        static int64_t span = -2;  // (LARECOMP_LOG_BETWEEN_N=<n>: that many frames from it, the 2D draws' matrices in full)
        if (span == -2) span = getenv("LARECOMP_LOG_BETWEEN_N") ? atoll(getenv("LARECOMP_LOG_BETWEEN_N")) : 0;
        for (uint32_t i = 0; span && want >= 0 && no >= (uint64_t)want && no < (uint64_t)(want + span) && i < f->n; i++) {
            const Rec *r = &f->r[i], *a = r->pair >= 0 ? &was->r[r->pair] : NULL;
            if (r->space || !r->np || !r->pos[0]) continue;
            {   // (and how far its other blocks are from its partner's: normals, dual texture matrices, lights)
                float dn = 0, dd = 0, dl = 0;
                for (int k = 0; a && k < r->nn && k < a->nn; k++)
                    for (uint32_t x = 0; r->nrm[k] && a->nrm[k] && x < r->nrm_n; x++) dn = fmaxf(dn, fabsf(r->nrm[k][x] - a->nrm[k][x]));
                for (int k = 0; a && k < r->nd && k < a->nd; k++)
                    for (uint32_t x = 0; r->dtx[k] && a->dtx[k] && x < r->dtx_n; x++) dd = fmaxf(dd, fabsf(r->dtx[k][x] - a->dtx[k][x]));
                for (uint32_t x = 0; a && r->light && a->light && r->lit && a->lit && x < r->lit_n; x++) dl = fmaxf(dl, fabsf(r->lit[x] - a->lit[x]));
                if (dn > 0 || dd > 0 || dl > 0) LOG("[between] %llu #%u blocks differ: normals %.3f dual %.3f lights %.3f\n", (unsigned long long)no, i, dn, dd, dl);
                if (r->vert) {  // (its corners: as now, and where it's drawn from)
                    char cs[400];
                    int k2 = 0;
                    for (uint32_t x = 0; x < r->nv * 3 && x < 12; x++) k2 += snprintf(cs + k2, sizeof cs - (size_t)k2, " %.1f", r->vert[x]);
                    k2 += snprintf(cs + k2, sizeof cs - (size_t)k2, " | from%s", r->from ? "" : " none");
                    for (uint32_t x = 0; r->from && x < r->nv * 3 && x < 12; x++) k2 += snprintf(cs + k2, sizeof cs - (size_t)k2, " %.1f", r->from[x]);
                    LOG("[between] %llu #%u corners (%u, quads %d, view %d):%s\n", (unsigned long long)no, i, r->nv, r->quads, r->view, cs);
                }
            }
            const float *p = r->pos[0], *q = a && a->pos[0] ? a->pos[0] : NULL;
            static const float zero[64];
            const float *tx = r->np > 1 && r->pos[1] ? r->pos[1] + 56 : zero, *to = a && a->np > 1 && a->pos[1] ? a->pos[1] + 56 : zero;
            LOG("[between] %llu #%u <- %d: m0 %.3f %.3f %.3f %.1f / %.3f %.3f %.3f %.1f; was %.3f %.3f %.3f / %.3f %.3f %.3f; tex %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f was %.3f %.3f %.3f %.3f\n",
                (unsigned long long)no, i, r->pair, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], q ? q[0] : 0, q ? q[1] : 0, q ? q[2] : 0, q ? q[4] : 0, q ? q[5] : 0,
                q ? q[6] : 0, tx[0], tx[1], tx[2], tx[3], tx[4], tx[5], tx[6], tx[7], to[0], to[1], to[2], to[3]);
        }
        for (uint32_t i = 0; want >= 0 && no == (uint64_t)want && i < f->n; i++) {
            const Rec *r = &f->r[i], *a = r->pair >= 0 ? &was->r[r->pair] : NULL;
            if (!r->np) { LOG("[between] %u: no matrices, %u vertices\n", i, t->op[r->op].draw.count); continue; }
            Mtx m = first_matrix(r), o = a ? first_matrix(a) : m;
            LOG("[between] %u <- %d: %u vertices, %s, np %u, key %llx, %.1f apart; at %.1f %.1f %.1f size %.2f, was %.1f %.1f %.1f size %.2f; light %d nrm %d dtx %d\n", i, r->pair, t->op[r->op].draw.count,
                r->space ? "world" : "2D", r->np, (unsigned long long)r->key >> 40, a ? apart(f, r, a) : -1.f, m.m[0][3], m.m[1][3], m.m[2][3],
                sqrtf(m.m[0][0] * m.m[0][0] + m.m[1][0] * m.m[1][0] + m.m[2][0] * m.m[2][0]), o.m[0][3], o.m[1][3], o.m[2][3],
                sqrtf(o.m[0][0] * o.m[0][0] + o.m[1][0] * o.m[1][0] + o.m[2][0] * o.m[2][0]), r->light, r->nn, r->nd);
        }
    }
    uint64_t t1 = plat_now_ns();
    for (int i = 0; i < n; i++) out[i] = -1;
    // the game fills this frame's buffers again two frames on: what we draw from them is done by then
    Replayer *last = &slots[slot];
    if (last->busy) {
        VK_CHECK(vkWaitForFences(g_vk.dev, 1, &last->fence, VK_TRUE, UINT64_MAX));
        vkResetFences(g_vk.dev, 1, &last->fence);
        last->busy = false;
    }
    if (f->cut || !was->n || !f->n) return;
    bool any = false;
    for (int i = 0; i < n; i++) any |= part[i] < 0.999f;
    if (!any) return;
    slot = (slot + 1) % SLOTS;
    Replayer *s = &slots[slot];
    if (!s->pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &s->pool));
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &s->cb));
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &s->fence));
    }
    VK_CHECK(vkResetCommandPool(g_vk.dev, s->pool, 0));
    for (uint32_t i = 0; i < s->nsets; i++) vkResetDescriptorPool(g_vk.dev, s->sets[i], 0);
    s->cur = 0;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(s->cb, &bi));
    vk_full_barrier(s->cb);
    for (int i = 0; i < n; i++) {
        if (part[i] >= 0.999f) continue;
        static int whole = -1;  // (test) LARECOMP_BETWEEN_WHOLE=1: not part of the way but all of it - the game's frame, exactly
        if (whole < 0) whole = getenv("LARECOMP_BETWEEN_WHOLE") != NULL;
        GuestImage *g = play(s, t, f, was, whole ? 1.0f : part[i]);
        if (!g || !g->shadow) continue;
        next_picture = (next_picture + 1) % PICTURES;
        Picture *p = &pictures[next_picture];
        if (!p->img || p->w != g->sw || p->h != g->sh || p->format != g->format) {
            drop(p->img, p->mem, p->view, VK_NULL_HANDLE);
            p->img = image_new(g->format, 0, g->sw, g->sh, &p->mem);
            p->w = g->sw, p->h = g->sh, p->format = g->format;
            VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = p->img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                        .format = shown_format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &p->view));
        }
        copy_image(s->cb, g->shadow, p->img, g->format, g->sw, g->sh);
        vk_full_barrier(s->cb);
        out[i] = next_picture;
    }
    VK_CHECK(vkEndCommandBuffer(s->cb));
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &s->cb};
    vk_queue_lock();
    vk_guest_images_ready();
    VkResult r = vkQueueSubmit(g_vk.queue, 1, &si, s->fence);
    vk_queue_unlock();
    VK_CHECK(r);
    s->busy = true;
    t_read += t1 - t0, t_play += plat_now_ns() - t1;
    if (++counted % 600 == 0) {
        uint32_t space = 0, paired = 0;
        for (uint32_t i = 0; i < f->n; i++) space += f->r[i].space, paired += f->r[i].pair >= 0;
        LOG("[between] %u draws, %u in the world, %u as a frame ago, camera %s; %.2f ms reading, %.2f ms drawing a frame\n", f->n, space, paired,
            f->camera ? "known" : "unknown", t_read / 1e6 / (double)counted, t_play / 1e6 / (double)counted);
    }
}
void between_forget(void) { frames[0].n = frames[1].n = 0; }  // (a frame missed: nothing to go from)
