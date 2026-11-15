#include "core_product.hh"

#include <string.h>

/* 产品令牌：唯一字段是下标，值就是产品索引。产品只从 `tc_core_product_at` 拿到自己那一格，
   生命周期收回来时拿指针与表里那一格比对 —— 伪造的指针因此进不来。 */
struct tc_product {
    int index;
};

static tc_product             g_tokens[TC_CORE_MAX_PRODUCTS];
static const tc_product_desc* g_descs[TC_CORE_MAX_PRODUCTS];
static unsigned               g_product_count;
static unsigned char          g_active[TC_CORE_MAX_PRODUCTS];
static tc_product_state       g_state[TC_CORE_MAX_PRODUCTS];
static unsigned               g_pts_owned[TC_CORE_MAX_PRODUCTS];
static unsigned               g_pts_live[TC_CORE_MAX_PRODUCTS];
static unsigned               g_pts_failed[TC_CORE_MAX_PRODUCTS];

/* 1 = 刚 disable，本帧不调 stop；2 = 下一帧起，在途归零就调。分两档是为了兑现
   「disable 立刻返回、stop 至少晚一帧」——只用一个 bool 会在同一帧里就调掉。 */
static unsigned char g_stop_pending[TC_CORE_MAX_PRODUCTS];

static tc_core_verb g_verbs[TC_CORE_MAX_VERBS];
static unsigned     g_verb_count;

unsigned tc_core_product_count(void) { return g_product_count; }

tc_product* tc_core_product_at(unsigned index) {
    return index < g_product_count ? &g_tokens[index] : NULL;
}

int tc_core_product_index(const tc_product* token) {
    if (token == NULL) return -1;
    int i = token->index;
    if (i < 0 || (unsigned)i >= g_product_count) return -1;
    if (token != &g_tokens[i]) return -1; /* 只认自己发出去的令牌，挡住伪造指针 */
    return i;
}

int tc_core_product_find(const char* name) {
    if (name == NULL) return -1;
    for (unsigned i = 0; i < g_product_count; ++i) {
        if (g_descs[i]->name != NULL && strcmp(g_descs[i]->name, name) == 0) return (int)i;
    }
    return -1;
}

const char* tc_core_product_name(unsigned index) {
    return index < g_product_count ? g_descs[index]->name : NULL;
}

unsigned tc_core_product_needs(unsigned index) {
    return index < g_product_count ? g_descs[index]->needs : 0u;
}

const tc_product_desc* tc_core_product_desc(unsigned index) {
    return index < g_product_count ? g_descs[index] : NULL;
}

int tc_core_product_active(unsigned index) {
    return index < g_product_count && g_active[index] != 0 ? 1 : 0;
}

tc_product_state tc_core_product_state(unsigned index) {
    return index < g_product_count ? g_state[index] : TC_PRODUCT_DISABLED;
}

unsigned tc_core_product_points_owned(unsigned index) {
    return index < g_product_count ? g_pts_owned[index] : 0u;
}

unsigned tc_core_product_points_live(unsigned index) {
    return index < g_product_count ? g_pts_live[index] : 0u;
}

unsigned tc_core_product_points_failed(unsigned index) {
    return index < g_product_count ? g_pts_failed[index] : 0u;
}

int tc_core_product_stop_pending(unsigned index) {
    return index < g_product_count ? (int)g_stop_pending[index] : 0;
}

int tc_core_product_add(const tc_product_desc* desc) {
    if (desc == NULL || desc->name == NULL) return -1;
    if (g_product_count >= TC_CORE_MAX_PRODUCTS) return -1;
    unsigned index = g_product_count;
    g_descs[index] = desc;
    g_tokens[index].index = (int)index;
    g_product_count += 1;
    return (int)index;
}

void tc_core_product_set_active(unsigned index, int active) {
    if (index >= g_product_count) return;
    g_active[index] = active != 0 ? 1u : 0u;
}

void tc_core_product_set_state(unsigned index, tc_product_state state) {
    if (index >= g_product_count) return;
    g_state[index] = state;
}

void tc_core_product_set_points_owned(unsigned index, unsigned owned) {
    if (index >= g_product_count) return;
    g_pts_owned[index] = owned;
}

void tc_core_product_set_points_installed(unsigned index, unsigned live, unsigned failed) {
    if (index >= g_product_count) return;
    g_pts_live[index] = live;
    g_pts_failed[index] = failed;
}

void tc_core_product_set_stop_pending(unsigned index, int pending) {
    if (index >= g_product_count) return;
    g_stop_pending[index] = (unsigned char)pending;
}

const tc_core_verb* tc_core_verb_find(const char* name) {
    if (name == NULL) return NULL;
    for (unsigned i = 0; i < g_verb_count; ++i) {
        if (strcmp(g_verbs[i].name, name) == 0) return &g_verbs[i];
    }
    return NULL;
}

int tc_core_verb_add(int owner, const char* name, size_t reply_cap, tc_core_verb_fn fn) {
    if (g_verb_count >= TC_CORE_MAX_VERBS) return -1;
    if (tc_core_verb_find(name) != NULL) return -1;
    g_verbs[g_verb_count].name = name;
    g_verbs[g_verb_count].reply_cap = reply_cap;
    g_verbs[g_verb_count].fn = fn;
    g_verbs[g_verb_count].owner = owner;
    g_verb_count += 1;
    return 0;
}

void tc_core_verb_drop_owner(int owner) {
    unsigned kept = 0;
    for (unsigned i = 0; i < g_verb_count; ++i) {
        if (g_verbs[i].owner == owner) continue;
        g_verbs[kept++] = g_verbs[i];
    }
    g_verb_count = kept;
}
