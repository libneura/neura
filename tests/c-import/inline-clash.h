/* A static inline function is called through a wrapper that the import
   compiles into the image. The wrapper of sq would be called neura_inline_sq,
   which the header declares for another function: the import takes a name
   that no declaration of the translation unit has. */
static inline int sq(int x) { return x * x; }
static inline int neura_inline_sq(int x) { return x + 100; }
