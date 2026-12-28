/* The encoding kernels as a processor without SSE2 gets them, under names of
 * their own, for the comparison in kernel_tests.cpp. */
#undef __SSE2__
#define neura_k_encoding_base64_decode portable_base64_decode
#define neura_k_encoding_base64_encode portable_base64_encode
#define neura_k_encoding_hex_decode portable_hex_decode
#define neura_k_encoding_hex_encode portable_hex_encode
#define neura_k_encoding_utf8_check portable_utf8_check
#define neura_k_encoding_utf8_scalar_count portable_utf8_scalar_count
#define neura_k_encoding_utf8_validate portable_utf8_validate
#include "neura_encoding.c"
