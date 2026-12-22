/* A bounded YAML subset into aj (for importing orca.yaml): block mappings and sequences by
 * indentation, plain/quoted scalars, `|`/`>` block scalars, comments. Anchors, aliases, tags, flow
 * collections (other than empty [] {}), multiple documents and duplicate keys are errors, so a file
 * is either understood exactly or rejected whole. Scalars stay strings. */
#ifndef AA_YAML_MIN_H
#define AA_YAML_MIN_H
#include "core/json.h"
#define AA_YAML_MAX (256 * 1024)
aj *aa_yaml_parse(const char *s, size_t n, char *err, size_t en);
#endif
