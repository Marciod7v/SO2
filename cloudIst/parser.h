#ifndef PARSER__H
#define PARSER__H

#include <stddef.h>

/**
 * Parses the given null-terminated string as an unsigned decimal integer.
 * The conversion succeeds only if the entire string is consumed and no
 * overflow or conversion error occurs.
 *
 * @param str Null-terminated string to convert.
 * @param out Pointer where the converted value will be stored.
 *
 * @return 0 if the conversion succeeds.
 * @return 1 otherwise.
 */
int parse_size_t_arg(const char *str, size_t *out);

/**
 * Parses the given null-terminated string as a floating-point number.
 * The conversion succeeds only if the entire string is consumed and no
 * overflow or conversion error occurs.
 *
 * @param str Null-terminated string to convert.
 * @param out Pointer where the converted value will be stored.
 *
 * @return 0 if the conversion succeeds.
 * @return 1 otherwise.
 */
int parse_double_arg(const char *str, double *out);

#endif // PARSER__H
