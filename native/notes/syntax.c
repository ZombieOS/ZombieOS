/* NotesOS TextMate tokenizer. Resolve rule order at each line position, keep
 * begin/end contexts across lines, and overlay numbered captures on the scope.
 * Only the selected grammars are compiled; idle desktops allocate no regexes. */
#include "json.h"
#include <stdint.h>
#include <string.h>
struct asset {const char *scope,*extensions,*source;size_t size;};
extern const struct asset zos_notes_assets[];
struct ref {struct tree *tree;unsigned rule;};
struct installed {struct tree tree; char ext[64];};
static struct installed custom[12];
static struct tree builtin[64], theme;
static struct tree *active;
static uint32_t *colors;
static unsigned color_capacity;
static const uint32_t paper=0xeef8ef;
static bool equal(const char *a,const char *b){return a&&b&&!strcmp(a,b);}
static size_t length(const char *s){return s?strlen(s):0;}
static bool prefix(const char *s,const char *p,size_t n){return length(s)>=n&&!memcmp(s,p,n);}
static bool suffix(const char *s,const char *p){size_t n=length(s),k=length(p);return n>=k&&!memcmp(s+n-k,p,k);}
static unsigned lower(unsigned c){return c>='A'&&c<='Z'?c+32:c;}
static bool extension(const char *word,size_t n,const char *file) {
    size_t len=length(file);
    if(!n||len<n||(len>n&&file[len-n-1]!='.'))return false;
    for(size_t i=0;i<n;i++)if(lower((unsigned char)file[len-n+i])!=lower((unsigned char)word[i]))return false;
    return true;
}
static struct tree *load_builtin(unsigned i){
    if(i>=sizeof builtin/sizeof *builtin)return NULL;
    if(!builtin[i].count&&!tm_json(&builtin[i],zos_notes_assets[i].source,zos_notes_assets[i].size))return NULL;
    return &builtin[i];
}
static struct tree *grammar(const char *file,const char *scope,size_t scope_len) {
    for(unsigned i=0;i<sizeof custom/sizeof *custom;i++){
        struct tree *t=&custom[i].tree;if(!t->count)continue;
        if(scope){const char *s=tm_string(t,1,"scopeName");if(length(s)==scope_len&&prefix(s,scope,scope_len))return t;}
        else {
            unsigned f=tm_key(t,1,"fileTypes");
            if(f&&t->tokens[f].type=='[')
                for(unsigned j=f+1;j<t->tokens[f].after;j=t->tokens[j].after)
                    if(t->tokens[j].type=='"'&&extension(t->tokens[j].text,length(t->tokens[j].text),file))return t;
            if(extension(custom[i].ext,length(custom[i].ext),file))return t;
        }
    }
    for(unsigned i=0;zos_notes_assets[i].scope;i++){
        const struct asset *a=&zos_notes_assets[i];
        if(scope){if(length(a->scope)==scope_len&&prefix(a->scope,scope,scope_len))return load_builtin(i);continue;}
        const char *w=a->extensions;
        while(*w){const char *e=w;while(*e&&*e!=' ')e++;if(extension(w,(size_t)(e-w),file))return load_builtin(i);w=*e?e+1:e;}
    }
    return NULL;
}
static unsigned color_hex(const char *s){
    if(length(s)!=7||s[0]!='#')return 0;
    unsigned n=0;
    for(unsigned i=1;i<7;i++){unsigned c=lower((unsigned char)s[i]);if(c>='0'&&c<='9')c-='0';else if(c>='a'&&c<='f')c=c-'a'+10;else return 0;n=n*16+c;}
    return n|0x1000000;
}
static void consider(const char *selectors,const char *scope,uint32_t color,unsigned *best,uint32_t *out) {
    if(!selectors)return;
    for(const char *p=selectors;*p;){
        while(*p==' '||*p==',')p++;
        const char *end=p;while(*end&&*end!=',')end++;
        const char *right=end;while(right>p&&right[-1]==' ')right--;
        size_t n=(size_t)(right-p);
        if(n&&n>=*best&&prefix(scope,p,n)&&(scope[n]=='.'||!scope[n])){*best=(unsigned)n;*out=color&0xffffffu;}
        p=end;
    }
}
static uint32_t ink(const char *scope,uint32_t inherited){
    if(!scope)return inherited;
    static const struct {const char *prefix;uint32_t color;} defaults[]={
        {"comment",0x79aa83},{"string",0xf1c38d},{"keyword",0xb6a2ff},{"storage",0xb6a2ff},
        {"constant",0x83dccc},{"entity",0x86c9fc},{"support",0x86c9fc},{"variable",0xa9d6f5},
        {"markup.heading",0xb3e78e},{"markup.bold",0xf1c38d},{"markup",0x8ddbc8},{"invalid",0xff8e93}
    };
    for(unsigned i=0;i<sizeof defaults/sizeof *defaults;i++){
        size_t n=length(defaults[i].prefix);
        if(prefix(scope,defaults[i].prefix,n)&&(scope[n]=='.'||!scope[n])){inherited=defaults[i].color;break;}
    }
    if(!theme.count)return inherited;
    unsigned list=tm_key(&theme,1,"tokenColors"),best=0;
    if(!list||theme.tokens[list].type!='[')return inherited;
    for(unsigned i=list+1;i<theme.tokens[list].after;i=theme.tokens[i].after){
        const char *fg=tm_string(&theme,tm_key(&theme,i,"settings"),"foreground");
        unsigned color=color_hex(fg),s=tm_key(&theme,i,"scope");if(!color||!s)continue;
        if(theme.tokens[s].type=='"')consider(theme.tokens[s].text,scope,color,&best,&inherited);
        if(theme.tokens[s].type=='[')for(unsigned j=s+1;j<theme.tokens[s].after;j=theme.tokens[j].after)
            if(theme.tokens[j].type=='"')consider(theme.tokens[j].text,scope,color,&best,&inherited);
    }
    return inherited;
}
static OnigRegex compile(const char *s){
    size_t n=length(s);OnigRegex re=NULL;
    if(s&&n<=4096&&onig_new(&re,(const OnigUChar*)s,(const OnigUChar*)s+n,ONIG_OPTION_CAPTURE_GROUP,ONIG_ENCODING_UTF8,ONIG_SYNTAX_RUBY,NULL)==0)return re;
    return NULL;
}
static OnigRegex compiled(struct tree *t,unsigned r,const char *key){
    unsigned k=tm_key(t,r,key);if(!k||t->tokens[k].type!='"')return NULL;
    struct token *tok=&t->tokens[k];if(!tok->tried){tok->tried=true;tok->compiled=compile(tok->text);}return tok->compiled;
}
#define CAPTURES 32
struct hit {struct ref ref; int start,end,caps,a[CAPTURES],b[CAPTURES];bool closing,opening;};
struct context {struct ref ref;OnigRegex end;bool own;uint32_t base,inside;};
struct scan {const unsigned char *line;int len,from;unsigned budget;bool exhausted;struct hit hit;};
static void candidate(struct scan *s,struct ref ref,OnigRegex re,bool open,bool close,OnigRegion *region){
    if(!re||s->exhausted)return;
    if(!s->budget){s->exhausted=true;return;}s->budget--;
    int pos=onig_search(re,s->line,s->line+s->len,s->line+s->from,s->line+s->len,region,ONIG_OPTION_NONE);
    if(pos<0||pos>=s->hit.start||region->num_regs<1)return;
    struct hit *h=&s->hit; h->start=pos;h->end=region->end[0];h->opening=open;h->closing=close;h->ref=ref;
    h->caps=region->num_regs<CAPTURES?region->num_regs:CAPTURES;
    for(int i=0;i<h->caps;i++){h->a[i]=region->beg[i];h->b[i]=region->end[i];}
}
static void walk(struct scan *s,struct ref r,struct ref *seen,unsigned depth,OnigRegion *region){
    if(depth>=24||!r.rule||s->exhausted||s->hit.start==s->from)return;
    if(!s->budget){s->exhausted=true;return;} s->budget--;
    for(unsigned i=0;i<depth;i++)if(seen[i].tree==r.tree&&seen[i].rule==r.rule)return;
    seen[depth]=r;
    struct tree *t=r.tree;const char *incl=tm_string(t,r.rule,"include");
    if(incl){
        if(equal(incl,"$self")||equal(incl,"$base"))r=(struct ref){equal(incl,"$base")?active:t,1};
        else {
            const char *hash=incl;while(*hash&&*hash!='#')hash++;
            if(hash!=incl)r.tree=grammar(NULL,incl,hash-incl);
            if(!r.tree)return;
            r.rule=*hash?tm_key(r.tree,tm_key(r.tree,1,"repository"),hash+1):1;
        }
        walk(s,r,seen,depth+1,region);return;
    }
    unsigned match=tm_key(t,r.rule,"match"),begin=tm_key(t,r.rule,"begin");
    if(match||begin){candidate(s,r,compiled(t,r.rule,match?"match":"begin"),!match,false,region);return;}
    unsigned pats=tm_key(t,r.rule,"patterns");
    if(pats&&t->tokens[pats].type=='[')for(unsigned i=pats+1;i<t->tokens[pats].after;i=t->tokens[i].after)
        walk(s,(struct ref){t,i},seen,depth+1,region);
}
static OnigRegex end_expression(struct scan *s,struct hit *h,bool *own){
    struct tree *t=h->ref.tree;const char *end=tm_string(t,h->ref.rule,"end");
    if(!end)return NULL;
    bool dynamic=false;
    for(size_t j=0;end[j];j++)if(end[j]=='\\'&&end[j+1]){if(end[++j]>='1'&&end[j]<='9')dynamic=true;}
    if(!dynamic)return compiled(t,h->ref.rule,"end");
    char buf[1024];size_t n=0;
    for(size_t j=0;end[j];j++){
        if(n>=sizeof buf-2)return NULL;
        if(end[j]!='\\'||!end[j+1]){buf[n++]=end[j];continue;}
        char c=end[++j];
        if(c<'1'||c>'9'){buf[n++]='\\';buf[n++]=c;continue;}
        int group=c-'0';if(group>=h->caps||h->a[group]<0)continue;
        for(int k=h->a[group];k<h->b[group];k++){
            if(n>=sizeof buf-2)return NULL;
            unsigned char ch=s->line[k];
            if(ch<128 && !(ch>='A'&&ch<='Z')&&!(ch>='a'&&ch<='z')&&!(ch>='0'&&ch<='9')&&ch!='_')buf[n++]='\\';
            buf[n++]=(char)ch;
        }
    }
    buf[n]=0;*own=true;return compile(buf);
}
static void fill(uint32_t *out,int a,int b,uint32_t color){while(a<b)out[a++]=color;}
static void capture_ink(uint32_t *out,struct hit *h,uint32_t base){
    struct tree *t=h->ref.tree;unsigned caps=0;
    if(h->opening||h->closing)caps=tm_key(t,h->ref.rule,h->opening?"beginCaptures":"endCaptures");
    if(!caps)caps=tm_key(t,h->ref.rule,"captures");
    if(!caps)return;
    for(int i=0;i<h->caps;i++){
        if(h->a[i]<h->start||h->b[i]>h->end||h->b[i]<=h->a[i])continue;
        char key[3]={0};if(i<10)key[0]=(char)('0'+i);else {key[0]=(char)('0'+i/10);key[1]=(char)('0'+i%10);}
        const char *name=tm_string(t,tm_key(t,caps,key),"name");if(name)fill(out,h->a[i],h->b[i],ink(name,base));
    }
}
static bool tokenize(const unsigned char *data,unsigned n) {
    if(!active||!n)return false;
    OnigRegion *region=onig_region_new();if(!region)return false;
    struct context stack[25]={{.ref={active,1},.base=0xeef8ef,.inside=0xeef8ef}};
    struct ref seen[25];unsigned level=0;
    for(unsigned off=0;off<n;){
        unsigned len=0;while(off+len<n&&data[off+len]!='\n')len++;if(off+len<n)len++;
        struct scan s={.line=data+off,.len=(int)len,.budget=50000};
        uint32_t *out=colors+off;fill(out,0,(int)len,stack[level].inside);
        while(s.from<s.len && !s.exhausted){
            struct context *ctx=stack+level;struct ref r=ctx->ref;
            s.hit=(struct hit){.start=s.len+1};
            unsigned ordering = tm_key(r.tree,r.rule,"applyEndPatternLast");
            char flag = ordering ? r.tree->tokens[ordering].type : 0;
            bool end_last = flag == 't' || flag == '1';
            if(level&&!end_last)candidate(&s,r,ctx->end,false,true,region);
            unsigned p=tm_key(r.tree,r.rule,"patterns");
            if(p&&r.tree->tokens[p].type=='[')for(unsigned i=p+1;i<r.tree->tokens[p].after;i=r.tree->tokens[i].after)
                walk(&s,(struct ref){r.tree,i},seen,0,region);
            if(level&&end_last)candidate(&s,r,ctx->end,false,true,region);
            struct hit *h=&s.hit;
            if(h->start>s.len){fill(out,s.from,s.len,ctx->inside);break;}
            fill(out,s.from,h->start,ctx->inside);
            uint32_t base=h->closing?ctx->base:ink(tm_string(h->ref.tree,h->ref.rule,"name"),ctx->inside);
            fill(out,h->start,h->end,base);capture_ink(out,h,base);
            if(h->closing){if(ctx->own && ctx->end)onig_free(ctx->end);level--;}
            else if(h->opening && level<24){
                struct context next={.ref=h->ref,.base=base,.inside=ink(tm_string(h->ref.tree,h->ref.rule,"contentName"),base)};
                next.end=end_expression(&s,h,&next.own);stack[++level]=next;
            }
            /* A zero-width end can pop a context without consuming its parent's next token. */
            int next=h->end;
            if(next<=s.from&&!h->closing)next=s.from+1;
            s.from=next;
        }
        off+=len;
    }
    while(level){if(stack[level].own&&stack[level].end)onig_free(stack[level].end);level--;}
    onig_region_free(region,1);return true;
}
static void release_document(void){
    active=NULL;
    for(unsigned i=0;i<sizeof builtin/sizeof *builtin;i++)if(builtin[i].count)tm_drop(&builtin[i]);
    zos_grammar_free(colors);colors=NULL;color_capacity=0;
}
static bool install(const char *filename,const char *data,unsigned n) {
    struct tree t={0};if(!tm_json(&t,data,n))return false;
    if(suffix(filename,".color-theme.json")){
        unsigned k=tm_key(&t,1,"tokenColors");
        if(!k||t.tokens[k].type!='['){tm_drop(&t);return false;}
        tm_drop(&theme);theme=t;return true;
    }
    const char *scope=tm_string(&t,1,"scopeName");unsigned k=tm_key(&t,1,"patterns");
    if(!scope||!*scope||!k||t.tokens[k].type!='['){tm_drop(&t);return false;}
    for(unsigned i=0;i<sizeof custom/sizeof *custom;i++){
        struct installed *g=custom+i;
        if(g->tree.count&&!equal(tm_string(&g->tree,1,"scopeName"),scope))continue;
        size_t base=length(filename)-length(".tmLanguage.json");
        if(base>=sizeof g->ext)base=0;
        tm_drop(&g->tree);g->tree=t;memcpy(g->ext,filename,base);g->ext[base]=0;return true;
    }
    tm_drop(&t);return false;
}
/* 0 choose grammar, 1 paint, 2 import a grammar/theme from FileOS, 3 release
 * document, 4 forget imported definitions at sign out, 5 identify definition. */
uintptr_t zos_notes_syntax(uint32_t op,uintptr_t first,uint32_t size,uintptr_t second,uint32_t bytes) {
    if(op==3||op==4){
        release_document();
        if(op==4){for(unsigned i=0;i<sizeof custom/sizeof *custom;i++)tm_drop(&custom[i].tree);tm_drop(&theme);}
        return 0;
    }
    if(op==1){
        if(!active||!size||!first||size>1024*1024)return 0;
        if(size>color_capacity){uint32_t *p=zos_grammar_realloc(colors,(size_t)size*sizeof *p);if(!p)return 0;colors=p;color_capacity=size;}
        return tokenize((const unsigned char*)first,size)?(uintptr_t)colors:0;
    }
    if(!first||size>255)return 0;
    char name[256];memcpy(name,(const void*)first,size);name[size]=0;
    bool definition=suffix(name,".tmLanguage.json")||suffix(name,".color-theme.json");
    if(op==5)return definition;
    if(op==2)return definition && second && install(name,(const char*)second,bytes);
    if(op!=0)return 0;
    onig_set_parse_depth_limit(32);
    onig_set_retry_limit_in_match(10000);onig_set_retry_limit_in_search(10000);onig_set_match_stack_limit_size(32768);
    active=grammar(name,NULL,0);return active!=NULL;
}
