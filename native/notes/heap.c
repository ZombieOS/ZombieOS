/* NotesOS's allocator for Oniguruma and parsed grammar tables. Small blocks
 * share pages. Every empty chunk returns to the ordinary OS page allocator. */
#include "../desktop_pages.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
struct piece { size_t bytes; struct piece *next, *prev; unsigned used; };
struct chunk { struct chunk *next; size_t bytes; struct piece first; };
static struct chunk *chunks;
static size_t committed;
#define LIMIT (16u*1024u*1024u)
void *zos_grammar_alloc(size_t bytes) {
    if (bytes > LIMIT) return NULL;
    size_t n=(bytes+15u)&~(size_t)15u;
    if (!n) n=16;
    struct piece *b=NULL;
    for (struct chunk *c=chunks;c&&!b;c=c->next)
        for (struct piece *p=&c->first;p;p=p->next)
            if (!p->used && p->bytes>=n) { b=p; break; }
    if (!b) {
        size_t size=n+sizeof(struct chunk);
        if (size<16384) size=16384;
        size=(size+4095u)&~(size_t)4095u;
        if (size>LIMIT-committed) return NULL;
        struct chunk *c=zos_desktop_alloc(size);
        if (!c) return NULL;
        c->next=chunks; c->bytes=size; chunks=c; committed+=size;
        b=&c->first; *b=(struct piece){.bytes=size-sizeof(*c)};
    }
    if (b->bytes>=n+sizeof(*b)+16) {
        struct piece *tail=(void*)((uint8_t*)(b+1)+n);
        *tail=(struct piece){.bytes=b->bytes-n-sizeof(*b),.next=b->next,.prev=b};
        if (tail->next) tail->next->prev=tail;
        b->bytes=n; b->next=tail;
    }
    b->used=1;
    return b+1;
}
static void merge(struct piece *b) {
    struct piece *next=b->next;
    b->bytes+=next->bytes+sizeof(*b); b->next=next->next;
    if (b->next) b->next->prev=b;
}
void zos_grammar_free(void *ptr) {
    if (!ptr) return;
    struct piece *b=(struct piece*)ptr-1; b->used=0;
    if (b->next && !b->next->used) merge(b);
    if (b->prev && !b->prev->used) { b=b->prev; merge(b); }
    if (!b->prev && !b->next) {
        struct chunk *c=(void*)((char*)b - offsetof(struct chunk,first));
        struct chunk **link=&chunks;
        while (*link!=c) link=&(*link)->next;
        *link=c->next; committed-=c->bytes; zos_desktop_free(c);
    }
}
void *zos_grammar_realloc(void *ptr,size_t n) {
    if (!ptr) return zos_grammar_alloc(n);
    if (!n) { zos_grammar_free(ptr); return NULL; }
    struct piece *b=(struct piece*)ptr-1;
    if (b->bytes>=n) return ptr;
    void *dst=zos_grammar_alloc(n);
    if (dst) { memcpy(dst,ptr,b->bytes); zos_grammar_free(ptr); }
    return dst;
}
void *zos_grammar_calloc(size_t n,size_t s) {
    if (n && s>SIZE_MAX/n) return NULL;
    void *p=zos_grammar_alloc(n*s);
    if (p) memset(p,0,n*s);
    return p;
}
