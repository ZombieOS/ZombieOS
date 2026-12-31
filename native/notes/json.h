#ifndef ZOS_NOTES_JSON_H
#define ZOS_NOTES_JSON_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "onig/oniguruma.h"
struct token {
    unsigned after;
    char type;
    char *text;
    OnigRegex compiled;
    bool tried;
};
struct tree { char *bytes; struct token *tokens; unsigned count,capacity; };
void *zos_grammar_alloc(size_t);
void *zos_grammar_realloc(void *,size_t);
void *zos_grammar_calloc(size_t,size_t);
void zos_grammar_free(void *);
bool tm_json(struct tree *,const char *,size_t);
void tm_drop(struct tree *);
unsigned tm_key(const struct tree *, unsigned, const char *);
const char *tm_string(const struct tree *,unsigned,const char *);
#endif
