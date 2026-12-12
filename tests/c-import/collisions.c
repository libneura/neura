#include "collisions.h"

int32_t counter = 5;

int32_t either_size(void) { return (int32_t)sizeof(union either); }

int32_t members_get(const struct members *value, int32_t index) { return ((const int32_t *)value)[index]; }
void members_fill(struct members *value) {
    for (int32_t k = 0; k < 12; k++) ((int32_t *)value)[k] = 100 + k;
}
int32_t grid_get(const struct grid *value, int32_t index) { return ((const int32_t *)value)[index]; }
void grid_fill(struct grid *value) {
    for (int32_t k = 0; k < 5; k++) ((int32_t *)value)[k] = 200 + k;
}
int32_t first_get(const struct first *value, int32_t index) { return index == 0 ? value->read : value->extra; }
double second_read(const struct second *value) { return value->read; }
int32_t second_tag(const struct second *value) { return value->tag; }
int32_t outer_get(const struct outer *value, int32_t index) { return ((const int32_t *)value)[index]; }
void outer_fill(struct outer *value) {
    value->inner.x = 300;
    value->read = 301;
    value->inner_ = 302;
}
int32_t words_get(const struct words *value, int32_t index) { return ((const int32_t *)value)[index]; }

int32_t aliases_get(const struct aliases *value, int32_t index) { return ((const int32_t *)value)[index]; }
void aliases_fill(struct aliases *value) {
    for (int32_t k = 0; k < 12; k++) ((int32_t *)value)[k] = 300 + k;
}
int32_t suffixed_get(const struct suffixed *value, int32_t index) { return index == 0 ? value->x : value->x_value; }
void suffixed_fill(struct suffixed *value) {
    value->x = 400;
    value->x_value = 401;
}
void first_fill(struct first *value) {
    value->read = 41;
    value->extra = 42;
}
void second_fill(struct second *value) {
    value->read = 4.5;
    value->tag = 6;
}
void words_fill(struct words *value) {
    value->record = 51;
    value->record_ = 52;
    value->last = 53;
}
int32_t holder_get(const struct holder *value, int32_t index) { return ((const int32_t *)value)[index]; }
void holder_fill(struct holder *value) {
    value->v.x = 500;
    value->s.s = 501;
    value->y = 502;
}
int32_t last(int32_t x) { return x + 7; }
int32_t neura_call_last(int32_t x) { return x + 9; }
int32_t neura_lookup(int32_t x) { return x + 1; }
int32_t c_segment_twice(int32_t x) { return x * 2; }
int32_t neura_call_early(int32_t x) { return x + 3; }

int32_t weigh(struct pair p, int32_t neura_arena, int32_t neura_result, int32_t c_value, int32_t neura_p,
              int32_t segment) {
    return p.a + 10 * p.b + 100 * neura_arena + 1000 * neura_result + 10000 * c_value + 100000 * neura_p +
           1000000 * segment;
}
struct pair make_pair(int32_t pair) {
    struct pair made = {pair, pair + 1};
    return made;
}
int32_t pair_diff(struct pair pair) { return pair.a - pair.b; }
int32_t unnamed(int32_t first, int32_t second) { return first * 10 + second; }

int32_t arena_k(struct neura_arena a) { return a.k; }
struct segment segment_make(int32_t s) {
    struct segment made = {s};
    return made;
}

int32_t early(int32_t x) { return x + 1000; }
int32_t late(int32_t x) { return x + 2000; }
int32_t tag_sum(const struct early *e, const struct late *l) {
    return e->one + e->two * 10 + l->one * 100 + l->two * 1000;
}

int32_t get_counter(void) { return counter * 10; }

int32_t without_prototype(void) { return 4242; }
