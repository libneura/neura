/* C names that collide with names the generated module uses itself: struct
   fields called like the members and locals of the generated class, enumerators
   and functions called like the module's helpers, parameters called like the
   locals of the generated bodies, a function called like a struct tag. The
   importer renames each of them with trailing underscores and leaves every
   other name as it is (ForeignInterop.md, C imports). */
#ifndef NEURA_TEST_COLLISIONS_H
#define NEURA_TEST_COLLISIONS_H

#include <stdint.h>

/* A field for each name that a struct class defines or uses: its static
   members read, of and layout, write_to, the parameter segment and the loop
   variable neura_index of write_to, two import aliases, and the class's own
   name. read_ is a C name, so the field read does not take that spelling. */
struct members {
    int32_t read;
    int32_t of;
    int32_t layout;
    int32_t write_to;
    int32_t segment;
    int32_t neura_index;
    int32_t c_segment;
    int32_t c_layout;
    int32_t members;
    int32_t read_;
    int32_t value;
    int32_t i;
};

/* A field for each import alias of the module, and fields of which one is the
   other's name followed by _value, as the parameters of of are. */
struct aliases {
    int32_t c_arena;
    int32_t c_descriptor;
    int32_t c_float32;
    int32_t c_float64;
    int32_t c_layout;
    int32_t c_linker;
    int32_t c_lookup;
    int32_t c_method;
    int32_t c_segment;
    int32_t c_value;
    int32_t c_value_layout;
    int32_t c_variadic;
};
struct suffixed {
    int32_t x;
    int32_t x_value;
};

/* An array field called read, a field called i, and one called neura_index. */
struct grid {
    int32_t i;
    int32_t read[3];
    int32_t neura_index;
};

/* Two structs with a read field of other types, and a union with one. */
struct first {
    int32_t read;
    int32_t extra;
};
struct second {
    double read;
    int8_t tag;
};
union either {
    int32_t read;
    float of;
};
int32_t either_size(void);

/* A field called like the class of another field, and like a C field. */
struct inner {
    int32_t x;
};
struct outer {
    struct inner inner;
    int32_t read;
    int32_t inner_;
};

/* Reserved words, and a field called like the renamed spelling. */
struct words {
    int32_t record;
    int32_t record_;
    int32_t last;
};

int32_t aliases_get(const struct aliases *value, int32_t index);
void aliases_fill(struct aliases *value);
int32_t suffixed_get(const struct suffixed *value, int32_t index);
void suffixed_fill(struct suffixed *value);
void first_fill(struct first *value);
void second_fill(struct second *value);
void words_fill(struct words *value);
int32_t members_get(const struct members *value, int32_t index);
void members_fill(struct members *value);
int32_t grid_get(const struct grid *value, int32_t index);
void grid_fill(struct grid *value);
int32_t first_get(const struct first *value, int32_t index);
double second_read(const struct second *value);
int32_t second_tag(const struct second *value);
int32_t outer_get(const struct outer *value, int32_t index);
void outer_fill(struct outer *value);
int32_t words_get(const struct words *value, int32_t index);

/* Enumerators called like the module's own names, and like a field. */
enum helpers { neura_present = 3, c_value = 4, neura_library = 5, plain_helper = 6 };
enum direction { read = 1, write = 2 };

/* Functions called like the module's own names, and like the helper of a
   function whose name has an underscore added: last is a reserved word, and
   neura_call_last would be the module's own helper of last_. */
int32_t last(int32_t x);
int32_t neura_call_last(int32_t x);
int32_t neura_lookup(int32_t x);
int32_t c_segment_twice(int32_t x);
int32_t neura_call_early(int32_t x);

/* Parameters called like the locals of the generated bodies, and like the
   struct class of the signature, and one without a name. */
struct pair {
    int32_t a;
    int32_t b;
};
int32_t weigh(struct pair p, int32_t neura_arena, int32_t neura_result, int32_t c_value, int32_t neura_p,
              int32_t segment);
struct pair make_pair(int32_t pair);
int32_t pair_diff(struct pair pair);
int32_t unnamed(int32_t, int32_t arg0);

/* A struct whose tag is a local of the generated bodies, by value. */
struct neura_arena {
    int32_t k;
};
struct segment {
    int32_t s;
};
struct value {
    int32_t x;
};
struct holder {
    struct value v;
    struct segment s;
    int32_t y;
};
int32_t holder_get(const struct holder *value, int32_t index);
void holder_fill(struct holder *value);
int32_t arena_k(struct neura_arena a);
struct segment segment_make(int32_t s);

/* A function and a struct tag with one name, in both orders. A C program
   writes struct early and early(...) side by side. */
int32_t early(int32_t x);
struct early {
    int32_t one;
    int32_t two;
};
struct late {
    int32_t one;
    int32_t two;
};
int32_t late(int32_t x);
int32_t tag_sum(const struct early *e, const struct late *l);

/* A global and a function called like the global's reader. */
extern int32_t counter;
int32_t get_counter(void);

/* A function declared without a prototype: one of no parameters. */
int32_t without_prototype();

#endif
