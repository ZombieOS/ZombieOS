/* X.509 profile for the guest HTTPS endpoints. Zig verifies the signatures,
 * validation times and issuer chain. This pass bounds and type-checks the DER
 * it will consume and enforces the certificate usages along that chain.
 * The trust anchors are supplied separately by the build. */
#include <stdbool.h>
#include "dns_name.h"
#include <stddef.h>
#include <stdint.h>

struct span { const uint8_t *p; size_t n; };

static bool same(struct span a, struct span b) {
    if (a.n != b.n) return false;
    for (size_t i = 0; i < a.n; i++) if (a.p[i] != b.p[i]) return false;
    return true;
}
#define OID(v,bytes) same((v),(struct span){(const uint8_t *)(bytes),sizeof(bytes)-1})

/* This profile uses only one-octet tags. DER lengths must be minimally
 * encoded, definite, and fully contained within the immediate parent. */
static bool take(struct span *src, uint8_t *tag, struct span *value) {
    if (src->n < 2) return false;
    *tag = src->p[0];
    if (!*tag || (*tag & 31) == 31) return false;
    size_t header = 2, n = src->p[1];
    if (n & 128) {
        unsigned sizes = n & 127;
        if (!sizes || sizes > 3 || sizes > src->n-2 || !src->p[2]) return false;
        n = 0;
        while (sizes--) n = n*256 + src->p[header++];
        if (n < 128) return false;
    }
    if (n > src->n - header) return false;
    *value = (struct span){src->p+header,n};
    src->p += header+n;
    src->n -= header+n;
    return true;
}

static bool field(struct span *src, uint8_t tag, struct span *value) {
    uint8_t actual;
    return take(src,&actual,value) && tag == actual;
}

static bool single(struct span src, uint8_t tag, struct span *value) {
    return field(&src,tag,value) && !src.n;
}

static bool oid(struct span *src, struct span *value) {
    if (!field(src,6,value) || !value->n) return false;
    bool start = true;
    for (size_t i = 0; i < value->n; i++) {
        if (start && value->p[i] == 0x80) return false;
        start = !(value->p[i] & 0x80);
    }
    return start;
}

static bool positive(struct span n) {
    if (!n.n || (n.p[0]&128)) return false;
    return n.p[0] || (n.n >= 2 && (n.p[1]&128));
}

static bool bits(struct span s) {
    if (!s.n || s.p[0] > 7) return false;
    return s.n == 1 ? !s.p[0] : !(s.p[s.n-1] & ((1u<<s.p[0])-1));
}

static bool bool_true(struct span s) {return s.n == 1 && s.p[0] == 0xff;}

static bool name(struct span seq) {
    while (seq.n) {
        struct span set;
        if (!field(&seq,0x31,&set) || !set.n) return false;
        while (set.n) {
            struct span pair, key, val;
            uint8_t tag;
            if (!field(&set,0x30,&pair) || !oid(&pair,&key) ||
                !take(&pair,&tag,&val) || pair.n || !val.n) return false;
            switch (tag) {
            case 0x0c: case 0x13: case 0x14: case 0x16: case 0x1c: case 0x1e: break;
            default: return false;
            }
        }
    }
    return true;
}

static unsigned pair_digits(const uint8_t *p) {return (p[0]-'0')*10 + (p[1]-'0');}

static bool timestamp(struct span *seq) {
    struct span v;
    uint8_t t;
    if (!take(seq,&t,&v)) return false;
    if (!((t==0x17 && v.n==13) || (t==0x18 && v.n==15)) || v.p[v.n-1]!='Z') return false;
    for (size_t i=0;i<v.n-1;i++) if (v.p[i]<'0' || v.p[i]>'9') return false;
    const uint8_t *p = v.p;
    unsigned year = pair_digits(p);
    if (t==0x18) {p+=2; year=100*year+pair_digits(p);}
    else year += year<50 ? 2000 : 1900;
    if (year<1970) return false;
    unsigned m=pair_digits(p+2), d=pair_digits(p+4);
    static const unsigned days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    unsigned leap = (year%4==0 && year%100!=0) || year%400==0;
    return m>=1 && m<=12 && d && d<=days[m-1]+(m==2 && leap) &&
           pair_digits(p+6)<24 && pair_digits(p+8)<60 && pair_digits(p+10)<60;
}

enum scheme {INVALID, RSA, ECDSA};

static enum scheme signature_alg(struct span seq) {
    struct span alg, null;
    if (!oid(&seq,&alg)) return INVALID;
    if (alg.n==9 && OID(((struct span){alg.p,8}),"\x2a\x86\x48\x86\xf7\x0d\x01\x01")
        && alg.p[8]>=11 && alg.p[8]<=13) {
        return !seq.n || (single(seq,5,&null) && !null.n) ? RSA : INVALID;
    }
    if (alg.n==8 && OID(((struct span){alg.p,7}),"\x2a\x86\x48\xce\x3d\x04\x03")
        && alg.p[7]>=2 && alg.p[7]<=4 && !seq.n) return ECDSA;
    return INVALID;
}

static bool spki(struct span seq) {
    struct span alg, key, id, param;
    if (!field(&seq,0x30,&alg) || !oid(&alg,&id) || !single(seq,3,&key) ||
        key.n < 2 || key.p[0]) return false;
    struct span data={key.p+1,key.n-1};
    if (OID(id,"\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01")) {
        struct span pair, n, e;
        if (alg.n && (!single(alg,5,&param) || param.n)) return false;
        if (!single(data,0x30,&pair) || !field(&pair,2,&n) || !single(pair,2,&e) ||
            !positive(n) || !positive(e)) return false;
        /* Restrict to high-bit-set moduli with exact supported bit lengths,
         * and a public exponent representable by the signature verifier. */
        if (n.p[0] || (n.n!=257 && n.n!=385 && n.n!=513) || !(n.p[n.n-1]&1)) return false;
        return e.n<=4 && (e.n>1 || e.p[0]>=3) && (e.p[e.n-1]&1);
    }
    if (!OID(id,"\x2a\x86\x48\xce\x3d\x02\x01") || !oid(&alg,&param) || alg.n || data.p[0]!=4) return false;
    return (OID(param,"\x2a\x86\x48\xce\x3d\x03\x01\x07") && data.n==65) ||
           (OID(param,"\x2b\x81\x04\x00\x22") && data.n==97);
}

static bool signature(struct span s, enum scheme scheme) {
    if (s.n<2 || s.p[0]) return false;
    if (scheme==RSA) return s.n==257 || s.n==385 || s.n==513;
    struct span pair,r,t;
    return scheme==ECDSA && single((struct span){s.p+1,s.n-1},0x30,&pair) &&
           field(&pair,2,&r) && single(pair,2,&t) && positive(r) && positive(t) &&
           r.n<=49 && t.n<=49;
}

static bool dns_equal(struct span dns, const char *s) {
    for (size_t i=0;i<dns.n;i++) {
        unsigned c=dns.p[i];
        if (c>='A' && c<='Z') c += 'a'-'A';
        if (!s[i] || c!=(uint8_t)s[i]) return false;
    }
    return !s[dns.n];
}

/* The guest has a single active TLS connection on the bootstrap CPU. */
static char requested_host[254];
static const char *expected_host = "identitytoolkit.googleapis.com";
static uint32_t expected_ipv4;
static bool verify_ip;
void zos_tls_policy_origin(int website) {
    verify_ip=false;
    expected_host = website ? "www.zombieos.com" : "identitytoolkit.googleapis.com";
}
int zos_tls_policy_host(const uint8_t *host, size_t n) {
    verify_ip=zos_ipv4_literal(host,n,&expected_ipv4);
    if (verify_ip) return 2;
    if (!zos_dns_normalize(host, n, requested_host)) return 0;
    expected_host = requested_host;
    return 1;
}

static bool dns_match(struct span v) {
    if (dns_equal(v, expected_host)) return true;
    if (v.n < 4 || v.p[0] != '*' || v.p[1] != '.') return false;
    const char *dot = expected_host;
    while (*dot && *dot != '.') ++dot;
    if (!*dot) return false;
    const char *next = dot + 1;
    while (*next && *next != '.') ++next;
    return *next && dns_equal((struct span){v.p+1, v.n-1}, dot);
}

static bool san(struct span bytes, bool *hostname_matches) {
    struct span names;
    if (!single(bytes,0x30,&names) || !names.n) return false;
    bool matches=false;
    while (names.n) {
        uint8_t tag;
        struct span v;
        if (!take(&names,&tag,&v) || !v.n) return false;
        if (tag==0x82) {
            if (v.n>253) return false;
            for (size_t i=0;i<v.n;i++) if (v.p[i]<33 || v.p[i]>126) return false;
            if (!verify_ip && dns_match(v)) matches=true;
        } else if (tag==0x87) {
            if (v.n!=4 && v.n!=16) return false;
            if (verify_ip && v.n==4) {
                uint32_t ip=(uint32_t)v.p[0]<<24 | (uint32_t)v.p[1]<<16 |
                            (uint32_t)v.p[2]<<8 | v.p[3];
                if (ip==expected_ipv4) matches=true;
            }
        } else return false;
    }
    *hostname_matches=matches;
    return true;
}

static bool basic_constraints(struct span value, unsigned depth) {
    struct span seq,b,n;
    if (!single(value,0x30,&seq)) return false;
    if (!depth) return !seq.n; /* DEFAULT cA=false is omitted in DER. */
    if (!field(&seq,1,&b) || !bool_true(b)) return false;
    if (!seq.n) return true;
    if (!single(seq,2,&n) || !n.n || n.n>4 || (n.p[0]&128) ||
        (n.n>1 && !n.p[0] && !(n.p[1]&128))) return false;
    unsigned max=0;
    for (size_t i=0;i<n.n;i++) max=max*256+n.p[i];
    return depth-1<=max;
}

static bool key_usage(struct span encoded, bool ca) {
    struct span value;
    if (!single(encoded,3,&value) || !bits(value) || value.n<2 || value.n>3) return false;
    if (value.n==3 && (value.p[2]!=0x80 || value.p[0]!=7)) return false;
    return ca ? (value.p[1]&4)!=0 : (value.p[1]&0x80) && !(value.p[1]&6);
}

static bool server_eku(struct span value) {
    struct span seq, id;
    bool found=false;
    if (!single(value,0x30,&seq) || !seq.n) return false;
    while (seq.n) {
        if (!oid(&seq,&id)) return false;
        if (OID(id,"\x2b\x06\x01\x05\x05\x07\x03\x01")) found=true;
    }
    return found;
}

static bool extensions(struct span bytes, unsigned depth, bool *hostname_matches) {
    struct span seq,seen[32];
    size_t count=0;
    bool ku=false, bc=false, dns=false, eku=false;
    if (!single(bytes,0x30,&seq)) return false;
    while (seq.n) {
        struct span entry,id,value,b;
        if (count>=32 || !field(&seq,0x30,&entry) || !oid(&entry,&id)) return false;
        for (size_t i=0;i<count;i++) if (same(id,seen[i])) return false;
        seen[count++]=id;
        bool critical=entry.n && entry.p[0]==1;
        if (critical && (!field(&entry,1,&b) || !bool_true(b))) return false;
        if (!single(entry,4,&value) || !value.n) return false;
        if (OID(id,"\x55\x1d\x13")) {
            if ((depth && !critical) || !basic_constraints(value,depth)) return false;
            bc=true;
        } else if (OID(id,"\x55\x1d\x0f")) {
            if (!key_usage(value,depth!=0)) return false;
            ku=true;
        } else if (OID(id,"\x55\x1d\x25")) {
            if (!server_eku(value)) return false;
            eku=true;
        } else if (OID(id,"\x55\x1d\x11")) {
            if (!san(value,hostname_matches)) return false;
            dns=true;
        } else {
            /* These restrictions must never be silently ignored. Other
             * noncritical opaque extensions are outside our validation policy. */
            if (critical || OID(id,"\x55\x1d\x1e") || OID(id,"\x55\x1d\x24") ||
                OID(id,"\x55\x1d\x21") || OID(id,"\x55\x1d\x36") ||
                OID(id,"\x55\x1d\x10") ||
                OID(id,"\x2b\x06\x01\x05\x05\x07\x01\x18") ||
                OID(id,"\x2b\x06\x01\x04\x01\xd6\x79\x02\x04\x03")) return false;
        }
    }
    return ku && (depth ? bc : (dns && eku));
}

int zos_tls_cert_policy(const uint8_t *der, size_t length, unsigned depth) {
    if (!der || !length || length>32768 || depth>4) return 0;
    bool hostname_matches=false;
    struct span cert,tbs,v,version,serial,algorithm,issuer,validity,subject,key,ext,outer,sig;
    if (!single((struct span){der,length},0x30,&cert) || !field(&cert,0x30,&tbs) ||
        !field(&tbs,0xa0,&v) || !single(v,2,&version) || version.n!=1 || version.p[0]!=2 ||
        !field(&tbs,2,&serial) || !positive(serial) || serial.n>20 ||
        !field(&tbs,0x30,&algorithm) || !field(&tbs,0x30,&issuer) || !issuer.n || !name(issuer) ||
        !field(&tbs,0x30,&validity) || !timestamp(&validity) || !timestamp(&validity) || validity.n ||
        !field(&tbs,0x30,&subject) || !name(subject) || !field(&tbs,0x30,&key) || !spki(key) ||
        !single(tbs,0xa3,&ext) || !extensions(ext,depth,&hostname_matches) ||
        !field(&cert,0x30,&outer) || !same(algorithm,outer) || !single(cert,3,&sig)) return 0;
    if (!signature(sig,signature_alg(algorithm))) return 0;
    /* Only 1 authorizes further validation. A well-formed leaf with a wrong
     * SAN gets its own error for the application, without relaxing the check. */
    return depth || hostname_matches ? 1 : -1;
}
