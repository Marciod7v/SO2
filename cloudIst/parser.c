#include "parser.h"

#include <errno.h>
#include <stdlib.h>

int parse_size_t_arg(const char *str, size_t *out) {
  char *end;
  errno = 0;

  if (str == NULL || str[0] == '\0' || str[0] == '-')
    return 1;

  unsigned long long value = strtoull(str, &end, 10);

  if (errno != 0 || *end != '\0')
    return 1;

  *out = (size_t)value;
  return 0;
}

int parse_double_arg(const char *str, double *out) {
  char *end;
  errno = 0;

  double value = strtod(str, &end);

  if (errno != 0 || *end != '\0')
    return 1;

  *out = value;
  return 0;
}
