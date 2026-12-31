/* Parse a grammar into a bounded flat token tree. Strings are unescaped once.
 * An object's after index lets an unknown property be skipped in one step. */
#include "json.h"
#include <string.h>
static bool white(char c) { return c==' '||c=='\r'||c=='\n'||c=='\t'; }
struct parser { struct tree *t; char *p,*end; };
static void space(struct parser *p) { while (p->p<p->end && white(*p->p)) ++p->p; }
static int hex4(struct parser *p) {
    if(p->end-p->p<4)return -1;
    int n=0;
    for(unsigned i=0;i<4;i++) {
        int c=(unsigned char)*p->p++;
        if(c>='0'&&c<='9')c-='0';
        else if(c>='A'&&c<='F')c=c-'A'+10;
        else if(c>='a'&&c<='f')c=c-'a'+10;
        else return -1;
        n=n*16+c;
    }
    return n;
}
static char *string(struct parser *p) {
    char *out=++p->p,*start=out;
    while(p->p<p->end) {
        unsigned c=(unsigned char)*p->p++;
        if(c=='"'){*out=0;return start;}
        if(c<32)return NULL;
        if(c!='\\'){*out++=(char)c;continue;}
        if(p->p==p->end)return NULL;
        c=(unsigned char)*p->p++;
        switch(c) {
        case '"': case '/': case '\\': *out++=(char)c;break;
        case 'b': *out++='\b'; break; case 'n': *out++='\n';break; case 'f': *out++='\f';break;
        case 'r': *out++='\r'; break; case 't': *out++='\t';break;
        case 'u': {
            int v=hex4(p);
            if(v<=0)return NULL;
            if(v>=0xd800 && v<0xdc00) {
                if(p->end-p->p<6||*p->p++!='\\'||*p->p++!='u')return NULL;
                int low=hex4(p);
                if(low<0xdc00||low>0xdfff)return NULL;
                v=0x10000+(v-0xd800)*1024+low-0xdc00;
            } else if(v>=0xdc00 && v<0xe000)return NULL;
            if(v<128)*out++=(char)v;
            else { if(v>=65536){*out++=(char)(240|(v>>18));*out++=(char)(128|((v>>12)&63));}
                   else if(v>=2048)*out++=(char)(224|(v>>12));
                   else {*out++=(char)(192|(v>>6)); *out++=(char)(128|(v&63));break;}
                   *out++=(char)(128|((v>>6)&63));*out++=(char)(128|(v&63)); }
            break;
        }
        default:return NULL;
        }
    }
    return NULL;
}
static bool number(struct parser *p) {
    char *s=p->p;
    if(*s=='-')++s;
    if(s==p->end)return false;
    if(*s=='0')++s;
    else { if(*s<'1'||*s>'9')return false;do {++s;} while(s<p->end && *s>='0'&&*s<='9'); }
    if(s<p->end&&*s=='.'){++s;char *first=s;while(s<p->end&&*s>='0'&&*s<='9')++s;if(s==first)return false;}
    if(s<p->end&&(*s=='e'||*s=='E')){++s;if(s<p->end&&(*s=='+'||*s=='-'))++s;
        char *first=s;while(s<p->end&&*s>='0'&&*s<='9')++s;if(s==first)return false;}
    p->p=s;return true;
}
static bool value(struct parser *p,unsigned depth) {
    struct tree *t=p->t; space(p);
    if(depth>48||p->p==p->end||t->count>=150000)return false;
    if(t->count+1==t->capacity) {
        unsigned cap=t->capacity*2;
        struct token *new=zos_grammar_realloc(t->tokens,cap*sizeof(*new));
        if(!new)return false;
        t->tokens=new;t->capacity=cap;
    }
    unsigned i=++t->count; char type=*p->p;
    t->tokens[i]=(struct token){.type=type};
    if(type=='"') {
        if(!(t->tokens[i].text=string(p)))return false;
    } else if(type=='{'||type=='[') {
        char end=type=='{'?'}':']';
        ++p->p;space(p);
        if(p->p<p->end&&*p->p!=end)for(;;) {
            if(type=='{') {
                if(*p->p!='"'||!value(p,depth+1))return false;
                space(p);if(p->p==p->end||*p->p++!=':')return false;
            }
            if(!value(p,depth+1))return false;
            space(p);
            if(p->p==p->end||*p->p!=',')break;
            ++p->p;space(p);if(p->p==p->end)return false;
        }
        if(p->p==p->end||*p->p++!=end)return false;
    } else if(type=='t'||type=='f'||type=='n') {
        const char *v=type=='t'?"true":type=='f'?"false":"null";
        size_t n=type=='f'?5:4;
        if((size_t)(p->end-p->p)<n||memcmp(p->p,v,n))return false;
        p->p+=n;
    } else if(!number(p))return false;
    t->tokens[i].after=t->count+1;return true;
}
bool tm_json(struct tree *t,const char *src,size_t n) {
    if(n>1024*1024||!src)return false;
    t->bytes=zos_grammar_alloc(n+1); t->capacity=32; t->tokens=zos_grammar_calloc(32,sizeof(struct token));
    if(t->bytes && t->tokens) {
        memcpy(t->bytes,src,n);t->bytes[n]=0;
        struct parser p={t,t->bytes,t->bytes+n};
        if(value(&p,0)){space(&p);if(p.p==p.end&&t->tokens[1].type=='{')return true;}
    }
    tm_drop(t);return false;
}
void tm_drop(struct tree *t) {
    if(t->tokens)for(unsigned i=1;i<=t->count;i++)if(t->tokens[i].compiled)onig_free(t->tokens[i].compiled);
    zos_grammar_free(t->bytes);zos_grammar_free(t->tokens);*t=(struct tree){0};
}
unsigned tm_key(const struct tree *t,unsigned obj,const char *name) {
    if(!obj||t->tokens[obj].type!='{')return 0;
    for(unsigned i=obj+1;i<t->tokens[obj].after;i=t->tokens[i+1].after)
        if(!strcmp(t->tokens[i].text,name))return i+1;
    return 0;
}
const char *tm_string(const struct tree *t,unsigned obj,const char *name) {
    unsigned n=tm_key(t,obj,name);
    return n && t->tokens[n].type=='"' ? t->tokens[n].text : NULL;
}
