#include "core/core_point.hh"

static tc_core_point g_points[TC_MAX_POINTS];

tc_core_point* tc_core_point_at(unsigned index) {
    return index < TC_MAX_POINTS ? &g_points[index] : NULL;
}

int tc_core_point_owner(unsigned index) {
    return index < TC_MAX_POINTS ? g_points[index].owner : TC_OWNER_NONE;
}

tc_point_state tc_core_point_state(unsigned index) {
    return index < TC_MAX_POINTS ? g_points[index].state : TC_STATE_NONE;
}

tc_capability tc_core_point_cap(unsigned index) {
    return index < TC_MAX_POINTS ? g_points[index].cap : (tc_capability)0;
}

void tc_core_points_reset(void) {
    for (unsigned i = 0; i < TC_MAX_POINTS; ++i) {
        g_points[i] = (tc_core_point){0};
        g_points[i].owner = TC_OWNER_NONE;
    }
}

void tc_core_point_release_owner(int owner) {
    for (unsigned i = 0; i < TC_MAX_POINTS; ++i) {
        if (g_points[i].owner != owner) continue;
        g_points[i] = (tc_core_point){0};
        g_points[i].owner = TC_OWNER_NONE;
        g_points[i].state = TC_STATE_NONE;
    }
}
