/*
 * undname.c - MSVC's name undecoration, as DBGHELP's UnDecorateSymbolName
 * prints it, for Dungeon Siege's FuBi.
 *
 * FuBi, the engine's function binder, reads the exe's own export table and
 * parses each undecorated name as a C++ declaration ("public: bool __thiscall
 * Go::IsActor(void)const ") to learn the function's class, calling
 * convention, return and parameter types, which Skrit then calls by. So the
 * text must be the one Windows gives: its words, its spacing ("char const *",
 * "char * *", parameters joined by a bare comma, "> >" closing a template
 * whose last argument is one, "(void)const " with its trailing space).
 *
 * The grammar is the one Visual C++ 6 decorates with: names with their scope
 * chain and the ten-entry back-reference tables (names, and parameter types
 * longer than one letter; a template instantiation gets fresh ones), types,
 * template arguments, functions and their pointers. What the exports use is
 * covered and checked against LLVM's demangler (tools/undname_check.py);
 * the rest of the grammar goes as far as it is plain, and a name past it is
 * reported as not undecorated, as DBGHELP does when it cannot.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UNDNAME_NAME_ONLY 0x1000u

typedef struct {
    const char *p;
    int err;
    const char *names[10];
    int nnames;
    const char *params[10];
    int nparams;
    char arena[32768];
    size_t used;
} dm;

static char *store(dm *d, const char *s, size_t n) {
    if (d->used + n + 1 > sizeof d->arena) { d->err = 1; return (char *)""; }
    char *r = d->arena + d->used;
    memcpy(r, s, n);
    r[n] = 0;
    d->used += n + 1;
    return r;
}
static char *fmt(dm *d, const char *f, ...) {
    char tmp[8192];
    va_list ap;
    va_start(ap, f);
    int n = vsnprintf(tmp, sizeof tmp, f, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { d->err = 1; return (char *)""; }
    return store(d, tmp, (size_t)n);
}

static void memo_name(dm *d, const char *s) {
    if (d->nnames >= 10) return;
    for (int i = 0; i < d->nnames; i++) if (!strcmp(d->names[i], s)) return;
    d->names[d->nnames++] = s;
}

/* An encoded number: 0-9 are 1-10; else hex digits A-P ending in '@'; a
 * leading '?' negates. */
static long long number(dm *d) {
    int neg = 0;
    if (*d->p == '?') neg = 1, d->p++;
    if (*d->p >= '0' && *d->p <= '9') { long long v = *d->p++ - '0' + 1; return neg ? -v : v; }
    long long v = 0;
    while (*d->p >= 'A' && *d->p <= 'P') v = v * 16 + (*d->p++ - 'A');
    if (*d->p != '@') { d->err = 1; return 0; }
    d->p++;
    return neg ? -v : v;
}

static char *simple_name(dm *d) {
    const char *s = d->p;
    while (*d->p && *d->p != '@') d->p++;
    if (!*d->p || d->p == s) { d->err = 1; return (char *)""; }
    char *r = store(d, s, (size_t)(d->p - s));
    d->p++;
    return r;
}

static char *type(dm *d, int memo_ctx);
static char *indirect(dm *d, char kind);
static char *qualified(dm *d, int is_type, char **leaf_out);
static char *fn_params(dm *d);
static const char *symbol_tail(dm *d, char *name, char *leaf, uint32_t flags, int need_end);

/* "<...>" or "<... >": a list ending in '>' gets a space first. */
static char *close_template(dm *d, const char *name, const char *args) {
    size_t n = strlen(args);
    return fmt(d, "%s<%s%s>", name, args, n && args[n - 1] == '>' ? " " : "");
}

static char *template_args(dm *d) {
    char buf[8192];
    size_t len = 0;
    buf[0] = 0;
    int first = 1;
    while (!d->err && *d->p && *d->p != '@') {
        char *a;
        if (d->p[0] == '$' && d->p[1] == '0') { d->p += 2; a = fmt(d, "%lld", number(d)); }
        else if (d->p[0] == '$' && d->p[1] == '1') {          /* &symbol */
            d->p += 2;
            if (*d->p != '?') { d->err = 1; break; }
            d->p++;
            char *leaf;
            char *q = qualified(d, 0, &leaf);
            /* the symbol's own type follows: skip it by parsing it */
            if (*d->p >= '0' && *d->p <= '4') { d->p++; type(d, 0); if (*d->p >= 'A' && *d->p <= 'D') d->p++; }
            else d->err = 1;
            a = fmt(d, "&%s", q);
        } else if (d->p[0] == '$' && d->p[1] == '$' && d->p[2] == 'V') { d->p += 3; continue; }   /* empty pack */
        else a = type(d, 0);
        size_t n = strlen(a);
        if (len + n + 2 >= sizeof buf) { d->err = 1; break; }
        if (!first) buf[len++] = ',';
        memcpy(buf + len, a, n + 1);
        len += n;
        first = 0;
    }
    if (*d->p != '@') { d->err = 1; return (char *)""; }
    d->p++;
    return store(d, buf, len);
}

/* ?$name@args@ : a fresh back-reference context for the name and its
 * arguments; the instantiation joins the outer table where it names a type
 * or a scope. */
static char *template_name(dm *d, int memo) {
    d->p += 2;
    const char *names[10], *params[10];
    int nn = d->nnames, np = d->nparams;
    memcpy(names, d->names, sizeof names), memcpy(params, d->params, sizeof params);
    d->nnames = 0, d->nparams = 0;
    char *nm = simple_name(d);
    memo_name(d, nm);
    char *args = template_args(d);
    memcpy(d->names, names, sizeof names), memcpy(d->params, params, sizeof params);
    d->nnames = nn, d->nparams = np;
    char *r = close_template(d, nm, args);
    if (memo) memo_name(d, r);
    return r;
}

static const char *operator_name(dm *d) {
    char c = *d->p++;
    switch (c) {
    case '0': return "\x01ctor";  case '1': return "\x01" "dtor";
    case '2': return "operator new"; case '3': return "operator delete";
    case '4': return "operator="; case '5': return "operator>>"; case '6': return "operator<<";
    case '7': return "operator!"; case '8': return "operator=="; case '9': return "operator!=";
    case 'A': return "operator[]"; case 'B': return "\x01" "conv"; case 'C': return "operator->";
    case 'D': return "operator*"; case 'E': return "operator++"; case 'F': return "operator--";
    case 'G': return "operator-"; case 'H': return "operator+"; case 'I': return "operator&";
    case 'J': return "operator->*"; case 'K': return "operator/"; case 'L': return "operator%";
    case 'M': return "operator<"; case 'N': return "operator<="; case 'O': return "operator>";
    case 'P': return "operator>="; case 'Q': return "operator,"; case 'R': return "operator()";
    case 'S': return "operator~"; case 'T': return "operator^"; case 'U': return "operator|";
    case 'V': return "operator&&"; case 'W': return "operator||"; case 'X': return "operator*=";
    case 'Y': return "operator+="; case 'Z': return "operator-=";
    case '_':
        switch (*d->p++) {
        case '0': return "operator/="; case '1': return "operator%="; case '2': return "operator>>=";
        case '3': return "operator<<="; case '4': return "operator&="; case '5': return "operator|=";
        case '6': return "operator^="; case '7': return "`vftable'"; case '8': return "`vbtable'";
        case 'U': return "operator new[]"; case 'V': return "operator delete[]";
        default: break;
        }
        /* fall through */
    default:
        d->err = 1;
        return "";
    }
}

/* The leaf (function or type name), then its scopes to '@'. Returns
 * "a::b::leaf"; *leaf_out is the leaf alone. */
static char *qualified(dm *d, int is_type, char **leaf_out) {
    char *leaf;
    const char *op = NULL;
    if (*d->p >= '0' && *d->p <= '9') {
        int i = *d->p++ - '0';
        if (i >= d->nnames) { d->err = 1; return (char *)""; }
        leaf = (char *)d->names[i];
    } else if (d->p[0] == '?' && d->p[1] == '$') leaf = template_name(d, is_type);
    else if (!is_type && d->p[0] == '?') { d->p++; op = operator_name(d); leaf = (char *)op; }
    else { leaf = simple_name(d); memo_name(d, leaf); }
    char *scopes[32];
    int ns = 0;
    while (!d->err && *d->p && *d->p != '@') {
        char *s;
        if (*d->p >= '0' && *d->p <= '9') {
            int i = *d->p++ - '0';
            if (i >= d->nnames) { d->err = 1; break; }
            s = (char *)d->names[i];
        } else if (d->p[0] == '?' && d->p[1] == '$') s = template_name(d, 1);
        else if (d->p[0] == '?' && d->p[1] == 'A') {          /* ?A0x...@: an anonymous namespace */
            d->p++;
            simple_name(d);
            s = (char *)"`anonymous namespace'";
        } else if (d->p[0] == '?' && d->p[1] >= '0' && d->p[1] <= '9' &&
                   d->p[2] == '?' && d->p[3] == '?') {       /* ?N??: a function-local scope */
            int n = d->p[1] - '0';
            d->p += 4;
            char *fnleaf = NULL;
            char *fn = qualified(d, 0, &fnleaf);
            const char *sig = d->err ? NULL : symbol_tail(d, fn, fnleaf, 0, 0);
            if (!sig) { d->err = 1; break; }
            s = fmt(d, "`%s'::`%d'", sig, n + 1);
        } else if (d->p[0] == '?') { d->err = 1; break; }
        else { s = simple_name(d); memo_name(d, s); }
        if (ns < 32) scopes[ns++] = s;
    }
    if (*d->p != '@') { d->err = 1; return (char *)""; }
    d->p++;
    /* a structor is named after its class */
    if (op && op[0] == '\x01') {
        if (!ns) { d->err = 1; return (char *)""; }
        const char *cls = scopes[0];
        char base[512];
        snprintf(base, sizeof base, "%s", cls);
        char *lt = strchr(base, '<');
        if (lt) *lt = 0;
        if (!strcmp(op + 1, "ctor")) leaf = fmt(d, "%s", base);
        else if (!strcmp(op + 1, "dtor")) leaf = fmt(d, "~%s", base);
        else leaf = (char *)"operator ";                     /* conversion: its type comes later */
    }
    char out[8192];
    size_t len = 0;
    out[0] = 0;
    for (int i = ns - 1; i >= 0; i--) {
        size_t n = strlen(scopes[i]);
        if (len + n + 3 >= sizeof out) { d->err = 1; return (char *)""; }
        memcpy(out + len, scopes[i], n), len += n;
        out[len++] = ':', out[len++] = ':';
    }
    size_t n = strlen(leaf);
    if (len + n + 1 >= sizeof out) { d->err = 1; return (char *)""; }
    memcpy(out + len, leaf, n + 1), len += n;
    if (leaf_out) *leaf_out = leaf;
    return store(d, out, len);
}

static const char *cv_text(char c) {
    switch (c) {
    case 'A': return "";
    case 'B': return " const";
    case 'C': return " volatile";
    case 'D': return " const volatile";
    default: return NULL;
    }
}

static const char *calling_convention(dm *d) {
    switch (*d->p++) {
    case 'A': case 'B': return "__cdecl";
    case 'C': case 'D': return "__pascal";
    case 'E': case 'F': return "__thiscall";
    case 'G': case 'H': return "__stdcall";
    case 'I': case 'J': return "__fastcall";
    default: d->err = 1; return "";
    }
}

/* A function type after its calling convention: "<ret>", "(<params>)". */
static void function_type(dm *d, char **ret, char **params) {
    if (*d->p == '@') { d->p++; *ret = (char *)""; }
    else if (*d->p == '?') {                                  /* ?A / ?B: the result's own qualifier */
        d->p++;
        const char *cv = cv_text(*d->p++);
        if (!cv) { d->err = 1; return; }
        char *t = type(d, 0);
        *ret = fmt(d, "%s%s", t, cv);
    } else if (*d->p == 'Q' || *d->p == 'R' || *d->p == 'S') {
        /* A pointer result's own qualifier (T * const f()) is not in the
         * text: FuBi binds such a function only without it. The one export
         * with one is nema::Aspect::GetGoid, Skrit's owner.goid in every
         * animation script; written "* const" (or "*const") FuBi passes over
         * it, and each statement that names owner.goid (the scripts'
         * SendWorldMessage and PostWorldMessage, the "weapon fired" and
         * "animation done" messages melee and the menu's fidgets wait for)
         * is dropped. On Windows those messages arrive. */
        d->p++;
        *ret = indirect(d, 'P');
    } else *ret = type(d, 0);
    *params = fn_params(d);
    if (*d->p == 'Z') d->p++;                                  /* throw(...) */
    else if (d->p[0] == '_' && d->p[1] == 'E') d->p += 2;      /* noexcept */
    else d->err = 1;
}

/* Pointer or reference: the referent's text and the operator. */
static char *indirect(dm *d, char kind) {
    const char *ptr_cv;
    switch (kind) {
    case 'P': ptr_cv = ""; break;
    case 'Q': ptr_cv = " const"; break;
    case 'R': ptr_cv = " volatile"; break;
    case 'S': ptr_cv = " const volatile"; break;
    case 'A': ptr_cv = ""; break;
    case 'B': ptr_cv = " volatile"; break;
    default: d->err = 1; return (char *)"";
    }
    const char *op = (kind == 'A' || kind == 'B') ? "&" : "*";
    if (*d->p == '6') {                                        /* to a function */
        d->p++;
        const char *cc = calling_convention(d);
        char *ret, *params;
        function_type(d, &ret, &params);
        return fmt(d, "%s (%s%s%s)(%s)", ret, cc, op, ptr_cv, params);
    }
    if (*d->p == 'E') d->p++;                                  /* __ptr64: not on Win32 */
    const char *cv = cv_text(*d->p);
    if (!cv) { d->err = 1; return (char *)""; }
    d->p++;
    char *t = type(d, 0);
    return fmt(d, "%s%s %s%s", t, cv, op, ptr_cv);
}

static char *type(dm *d, int memo_ctx) {
    (void)memo_ctx;
    char c = *d->p;
    if (!c) { d->err = 1; return (char *)""; }
    if (c >= '0' && c <= '9') {
        d->p++;
        int i = c - '0';
        if (i >= d->nparams) { d->err = 1; return (char *)""; }
        return (char *)d->params[i];
    }
    d->p++;
    switch (c) {
    case 'C': return (char *)"signed char";
    case 'D': return (char *)"char";
    case 'E': return (char *)"unsigned char";
    case 'F': return (char *)"short";
    case 'G': return (char *)"unsigned short";
    case 'H': return (char *)"int";
    case 'I': return (char *)"unsigned int";
    case 'J': return (char *)"long";
    case 'K': return (char *)"unsigned long";
    case 'M': return (char *)"float";
    case 'N': return (char *)"double";
    case 'O': return (char *)"long double";
    case 'X': return (char *)"void";
    case '_':
        switch (*d->p++) {
        case 'D': return (char *)"__int8";
        case 'E': return (char *)"unsigned __int8";
        case 'F': return (char *)"__int16";
        case 'G': return (char *)"unsigned __int16";
        case 'H': return (char *)"__int32";
        case 'I': return (char *)"unsigned __int32";
        case 'J': return (char *)"__int64";
        case 'K': return (char *)"unsigned __int64";
        case 'N': return (char *)"bool";
        case 'W': return (char *)"wchar_t";
        default: d->err = 1; return (char *)"";
        }
    case 'T': return fmt(d, "union %s", qualified(d, 1, NULL));
    case 'U': return fmt(d, "struct %s", qualified(d, 1, NULL));
    case 'V': return fmt(d, "class %s", qualified(d, 1, NULL));
    case 'W': {
        static const char *const under[8] = { "char ", "unsigned char ", "short ", "unsigned short ", "",
                                               "unsigned int ", "long ", "unsigned long " };
        char k = *d->p++;
        if (k < '0' || k > '7') { d->err = 1; return (char *)""; }
        return fmt(d, "enum %s%s", under[k - '0'], qualified(d, 1, NULL));
    }
    case 'P': case 'Q': case 'R': case 'S': case 'A': case 'B':
        return indirect(d, c);
    case 'Y': {                                               /* array: dimensions, element */
        long long nd = number(d);
        char dims[256] = "";
        for (long long i = 0; i < nd && !d->err; i++) {
            char one[32];
            snprintf(one, sizeof one, "[%lld]", number(d));
            strncat(dims, one, sizeof dims - strlen(dims) - 1);
        }
        char *t = type(d, 0);
        return fmt(d, "%s %s", t, dims);
    }
    case '?': {                                               /* a qualified type (?A, ?B) */
        const char *cv = cv_text(*d->p++);
        if (!cv) { d->err = 1; return (char *)""; }
        char *t = type(d, 0);
        return fmt(d, "%s%s", t, cv);
    }
    default:
        d->err = 1;
        return (char *)"";
    }
}

/* Parameters to '@' (then the throw spec) or 'Z' (varargs), or 'X' alone. */
static char *fn_params(dm *d) {
    if (*d->p == 'X') { d->p++; return (char *)"void"; }
    char buf[8192];
    size_t len = 0;
    buf[0] = 0;
    int first = 1;
    while (!d->err) {
        if (*d->p == '@') { d->p++; break; }
        if (*d->p == 'Z') {
            d->p++;
            if (len + 5 >= sizeof buf) { d->err = 1; break; }
            if (!first) buf[len++] = ',';
            memcpy(buf + len, "...", 4), len += 3;
            break;
        }
        if (!*d->p) { d->err = 1; break; }
        const char *start = d->p;
        char *a = type(d, 1);
        if (d->err) break;
        if (d->p - start > 1 && d->nparams < 10) d->params[d->nparams++] = a;
        size_t n = strlen(a);
        if (len + n + 2 >= sizeof buf) { d->err = 1; break; }
        if (!first) buf[len++] = ',';
        memcpy(buf + len, a, n + 1), len += n;
        first = 0;
    }
    return store(d, buf, len);
}

/* ??_B?N??<function>@Z@5M : the guard of a function-local static. MSVC prints
 * the local scope, then `local static guard'{M+1}. */
static const char *guard_symbol(dm *d, uint32_t flags) {
    if (d->p[0] != '?' || d->p[1] < '0' || d->p[1] > '9' ||
        d->p[2] != '?' || d->p[3] != '?') return NULL;
    int n = d->p[1] - '0';
    d->p += 4;
    char *leaf = NULL;
    char *fn = qualified(d, 0, &leaf);
    const char *sig = d->err ? NULL : symbol_tail(d, fn, leaf, flags & ~(uint32_t)UNDNAME_NAME_ONLY, 0);
    if (!sig) return NULL;
    if (*d->p++ != '@' || *d->p++ != '5') return NULL;
    int m = *d->p++ - '0';
    if (m < 0 || m > 9 || *d->p) return NULL;
    return fmt(d, "`%s'::`%d'::`local static guard'{%d}", sig, n + 1, m + 1);
}

/* Once the name is parsed: the access, storage, type and parameters. need_end
 * asks that the mangled text end here (a whole symbol, not a nested one). */
static const char *symbol_tail(dm *d, char *name, char *leaf, uint32_t flags, int need_end) {
    if (flags & UNDNAME_NAME_ONLY) return name;
    char k = *d->p++;
    const char *access = "", *storage = "";
    int member = 0, is_data = 0;
    switch (k) {
    case 'A': case 'B': access = "private: "; member = 1; break;
    case 'C': case 'D': access = "private: "; storage = "static "; break;
    case 'E': case 'F': access = "private: "; storage = "virtual "; member = 1; break;
    case 'I': case 'J': access = "protected: "; member = 1; break;
    case 'K': case 'L': access = "protected: "; storage = "static "; break;
    case 'M': case 'N': access = "protected: "; storage = "virtual "; member = 1; break;
    case 'Q': case 'R': access = "public: "; member = 1; break;
    case 'S': case 'T': access = "public: "; storage = "static "; break;
    case 'U': case 'V': access = "public: "; storage = "virtual "; member = 1; break;
    case 'Y': case 'Z': break;
    case '0': access = "private: "; storage = "static "; is_data = 1; break;
    case '1': access = "protected: "; storage = "static "; is_data = 1; break;
    case '2': access = "public: "; storage = "static "; is_data = 1; break;
    case '3': case '4': is_data = 1; break;
    default: return NULL;
    }
    if (is_data) {
        char *t = type(d, 0);
        const char *cv = cv_text(*d->p);
        if (d->err || !cv) return NULL;
        d->p++;
        if (need_end && *d->p) return NULL;
        return fmt(d, "%s%s%s%s %s", access, storage, t, cv, name);
    }
    const char *this_cv = "";
    if (member) {
        if (*d->p == 'E') d->p++;                               /* __ptr64 */
        switch (*d->p++) {
        case 'A': this_cv = ""; break;
        case 'B': this_cv = "const "; break;
        case 'C': this_cv = "volatile "; break;
        case 'D': this_cv = "const volatile "; break;
        default: return NULL;
        }
    }
    const char *cc = calling_convention(d);
    char *ret, *params;
    function_type(d, &ret, &params);
    if (d->err || (need_end && *d->p)) return NULL;
    if (!strcmp(leaf, "operator ")) {                           /* a conversion: operator <its result> */
        name = fmt(d, "%s%s", name, ret);
        ret = (char *)"";
    }
    return fmt(d, "%s%s%s%s%s %s(%s)%s", access, storage, ret, *ret ? " " : "", cc, name, params, this_cv);
}

/* The whole symbol. Returns the text, or NULL. */
static const char *undecorate(dm *d, const char *mangled, uint32_t flags) {
    d->p = mangled;
    if (*d->p != '?') return NULL;
    d->p++;
    if (d->p[0] == '?' && d->p[1] == '_' && d->p[2] == 'C') return NULL;   /* a string literal */
    if (d->p[0] == '?' && d->p[1] == '_' && d->p[2] == 'B') {              /* a local static guard */
        d->p += 3;
        return guard_symbol(d, flags);
    }
    char *leaf;
    char *name = qualified(d, 0, &leaf);
    if (d->err) return NULL;
    return symbol_tail(d, name, leaf, flags, 1);
}

/* UnDecorateSymbolName's work: the length written, 0 when it is not a name
 * this can undecorate. */
int ds_undname(const char *mangled, char *out, int n, uint32_t flags) {
    if (!mangled || !out || n <= 0) return 0;
    dm *d = (dm *)calloc(1, sizeof *d);
    if (!d) return 0;
    const char *r = undecorate(d, mangled, flags);
    int len = 0;
    if (r && !d->err) {
        len = (int)strlen(r);
        if (len >= n) len = n - 1;
        memcpy(out, r, (size_t)len);
        out[len] = 0;
    }
    free(d);
    return len;
}

#ifdef UNDNAME_MAIN
/* undname_check.py runs this over the exports: one name a line in, one out */
int main(void) {
    char line[4096], out[4096];
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        int n = ds_undname(line, out, sizeof out, 0x800);
        printf("%s\n", n ? out : "!");
    }
    return 0;
}
#endif
