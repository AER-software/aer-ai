/* A bounded TOML subset into aj (for importing .paradev/config.toml): [tables] and [dotted.tables],
 * bare/quoted/dotted keys, basic and literal strings (single- and multi-line), integers, floats,
 * booleans and arrays (across lines, trailing comma allowed). Inline tables, arrays of tables,
 * dates/times, duplicate keys and tables defined twice are errors, so a file is either understood
 * exactly or rejected whole. */
#ifndef AA_TOML_MIN_H
#define AA_TOML_MIN_H
#include "core/json.h"
#define AA_TOML_MAX (256 * 1024)
aj *aa_toml_parse(const char *s, size_t n, char *err, size_t en);
#endif
