/* Declarations that the import does not map. A use of each is an error that
   names the declaration and the reason (ForeignInterop.md, C imports). */
union either {
    int a;
    float b;
};
typedef union {
    int a;
    float b;
} anon_union;
typedef union either either_t;
struct has_union {
    int x;
    union either u;
};
struct has_anonymous_union {
    int x;
    union {
        int a;
        float b;
    };
};
struct has_anonymous_struct {
    int x;
    struct {
        int a;
        int b;
    };
};
int take_union(union either e);
union either give_union(void);
extern union either global_union;
extern int global_array[3];
extern _Thread_local int global_thread_local;
static int global_static = 1;
static int static_function(int x) { return x; }
int without_prototype();
typedef int (*handler_t)(int);
typedef long long wide_t;
enum color { RED, GREEN };
struct opaque;
#define EMPTY
#define VARIADIC(...) 1
long double long_double_result(long double x);
double _Complex complex_result(void);
__int128 wide_result(void);
typedef int vector4 __attribute__((vector_size(16)));
vector4 vector_result(void);
struct flexible {
    int n;
    int items[];
};
int ordinary_function(int x);
