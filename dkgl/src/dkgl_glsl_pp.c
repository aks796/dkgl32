/* dkgl_glsl_pp.c -- conditional compilation before the GLSL rewrite
 *
 * dkgl_glsl_rewrite() reads declarations and braces without a preprocessor,
 * which UE's and Unity's shaders (preprocessed already) never needed.
 * Godot's GLES3 shaders arrive as the whole template with #define'd
 * variants: "#ifdef A ... {  #else ... {  #endif" unbalances the braces and
 * "uniform vec4 x[MAX_VIEWS]" has no literal size. This pass resolves
 * #if/#ifdef/#ifndef/#elif/#else/#endif (inactive lines become blank, so
 * line numbers stay), keeps #define/#undef for uam's own preprocessor, and
 * replaces macros whose value is an integer literal in the code (array
 * sizes become literals). Pure C, no deko3d (the host tests run it too).
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dkgl_glsl.h"

#define PP_MAX_MACROS 512
#define PP_MAX_DEPTH 64

typedef struct {
  char name[64];
  char *body; /* trimmed, comments removed; "" when empty */
  bool function_like;
} Macro;

typedef struct {
  Macro m[PP_MAX_MACROS];
  int n;
} Macros;

typedef struct {
  char *s;
  size_t len, cap;
  bool oom;
} Out;

static void out_add(Out *o, const char *s, size_t n) {
  if (o->oom)
    return;
  if (o->len + n + 1 > o->cap) {
    size_t cap = o->cap ? o->cap * 2 : 8192;
    while (cap < o->len + n + 1)
      cap *= 2;
    char *p = realloc(o->s, cap);
    if (!p) {
      o->oom = true;
      return;
    }
    o->s = p;
    o->cap = cap;
  }
  memcpy(o->s + o->len, s, n);
  o->len += n;
  o->s[o->len] = '\0';
}

static bool ident_start(char c) { return isalpha((unsigned char)c) || c == '_'; }
static bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

static Macro *find_macro(Macros *ms, const char *name, size_t len) {
  for (int i = ms->n - 1; i >= 0; i--)
    if (strlen(ms->m[i].name) == len && !memcmp(ms->m[i].name, name, len))
      return &ms->m[i];
  return NULL;
}

static void undef_macro(Macros *ms, const char *name, size_t len) {
  Macro *m = find_macro(ms, name, len);
  if (m) {
    free(m->body);
    *m = ms->m[--ms->n];
  }
}

/* Copies a directive's text without comments and trims it. */
static char *clean_text(const char *s, size_t n) {
  char *t = malloc(n + 1);
  if (!t)
    return NULL;
  size_t k = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '/')
      break;
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'))
        i++;
      i++;
      t[k++] = ' ';
      continue;
    }
    if (s[i] == '\\' && i + 1 < n && (s[i + 1] == '\n' || s[i + 1] == '\r')) {
      t[k++] = ' ';
      continue;
    }
    t[k++] = s[i] == '\n' || s[i] == '\r' ? ' ' : s[i];
  }
  while (k && isspace((unsigned char)t[k - 1]))
    k--;
  t[k] = '\0';
  size_t b = 0;
  while (t[b] && isspace((unsigned char)t[b]))
    b++;
  if (b)
    memmove(t, t + b, k - b + 1);
  return t;
}

static void define_macro(Macros *ms, const char *text) {
  const char *p = text;
  if (!ident_start(*p))
    return;
  const char *name = p;
  while (ident_char(*p))
    p++;
  const size_t len = (size_t)(p - name);
  if (len >= sizeof(ms->m[0].name))
    return;
  undef_macro(ms, name, len);
  if (ms->n >= PP_MAX_MACROS)
    return;
  Macro *m = &ms->m[ms->n++];
  memcpy(m->name, name, len);
  m->name[len] = '\0';
  m->function_like = *p == '(';
  if (m->function_like) {
    while (*p && *p != ')')
      p++;
    if (*p)
      p++;
  }
  while (*p && isspace((unsigned char)*p))
    p++;
  m->body = strdup(p);
}

/* An integer literal ("16", "0x7F", "13u") with nothing else. */
static bool int_literal(const char *s, long long *v) {
  if (!s || !isdigit((unsigned char)s[0]))
    return false;
  char *end;
  long long x = strtoll(s, &end, 0);
  if (*end == 'u' || *end == 'U')
    end++;
  if (*end)
    return false;
  if (v)
    *v = x;
  return true;
}

/* ------------------------------------------------- #if expressions */

typedef struct {
  const char *p;
  bool error;
} Expr;

static void skip_ws(Expr *e) {
  while (*e->p && isspace((unsigned char)*e->p))
    e->p++;
}

static long long parse_cond(Expr *e);

static long long parse_primary(Expr *e) {
  skip_ws(e);
  const char c = *e->p;
  if (c == '(') {
    e->p++;
    long long v = parse_cond(e);
    skip_ws(e);
    if (*e->p == ')')
      e->p++;
    else
      e->error = true;
    return v;
  }
  if (c == '!') {
    e->p++;
    return !parse_primary(e);
  }
  if (c == '-') {
    e->p++;
    return -parse_primary(e);
  }
  if (c == '+') {
    e->p++;
    return parse_primary(e);
  }
  if (c == '~') {
    e->p++;
    return ~parse_primary(e);
  }
  if (isdigit((unsigned char)c)) {
    char *end;
    long long v = strtoll(e->p, &end, 0);
    while (*end == 'u' || *end == 'U' || *end == 'l' || *end == 'L')
      end++;
    e->p = end;
    return v;
  }
  if (ident_start(c)) {
    /* identifiers left after expansion (undefined macros) are 0 */
    while (ident_char(*e->p))
      e->p++;
    return 0;
  }
  e->error = true;
  return 0;
}

static long long parse_bin(Expr *e, int level) {
  static const char *const ops[][5] = {
      {"||"}, {"&&"}, {"|"}, {"^"}, {"&"}, {"==", "!="},
      {"<=", ">=", "<", ">"}, {"<<", ">>"}, {"+", "-"}, {"*", "/", "%"},
  };
  if (level == 10)
    return parse_primary(e);
  long long v = parse_bin(e, level + 1);
  for (;;) {
    skip_ws(e);
    const char *op = NULL;
    for (int i = 0; i < 5 && ops[level][i]; i++) {
      const size_t n = strlen(ops[level][i]);
      if (!strncmp(e->p, ops[level][i], n)) {
        /* "|" is not the start of "||", "&" not of "&&", "<" not of "<<" */
        if (n == 1 && (e->p[1] == e->p[0] || (e->p[0] == '<' && e->p[1] == '=') ||
                       (e->p[0] == '>' && e->p[1] == '=')))
          continue;
        op = ops[level][i];
        break;
      }
    }
    if (!op)
      return v;
    e->p += strlen(op);
    const long long r = parse_bin(e, level + 1);
    if (!strcmp(op, "||")) v = v || r;
    else if (!strcmp(op, "&&")) v = v && r;
    else if (!strcmp(op, "|")) v |= r;
    else if (!strcmp(op, "^")) v ^= r;
    else if (!strcmp(op, "&")) v &= r;
    else if (!strcmp(op, "==")) v = v == r;
    else if (!strcmp(op, "!=")) v = v != r;
    else if (!strcmp(op, "<=")) v = v <= r;
    else if (!strcmp(op, ">=")) v = v >= r;
    else if (!strcmp(op, "<")) v = v < r;
    else if (!strcmp(op, ">")) v = v > r;
    else if (!strcmp(op, "<<")) v <<= r;
    else if (!strcmp(op, ">>")) v >>= r;
    else if (!strcmp(op, "+")) v += r;
    else if (!strcmp(op, "-")) v -= r;
    else if (!strcmp(op, "*")) v *= r;
    else if (!strcmp(op, "/")) v = r ? v / r : 0;
    else if (!strcmp(op, "%")) v = r ? v % r : 0;
  }
}

static long long parse_cond(Expr *e) {
  long long c = parse_bin(e, 0);
  skip_ws(e);
  if (*e->p == '?') {
    e->p++;
    long long a = parse_cond(e);
    skip_ws(e);
    if (*e->p == ':')
      e->p++;
    long long b = parse_cond(e);
    return c ? a : b;
  }
  return c;
}

/* defined(X) / defined X first, then object-like macros (a few rounds). */
static char *expand_cond(Macros *ms, const char *text) {
  Out o = {0};
  for (const char *p = text; *p;) {
    if (ident_start(*p) && (p == text || !ident_char(p[-1]))) {
      const char *s = p;
      while (ident_char(*p))
        p++;
      if (p - s == 7 && !memcmp(s, "defined", 7)) {
        while (isspace((unsigned char)*p))
          p++;
        const bool paren = *p == '(';
        if (paren)
          p++;
        while (isspace((unsigned char)*p))
          p++;
        const char *n = p;
        while (ident_char(*p))
          p++;
        const bool def = find_macro(ms, n, (size_t)(p - n)) != NULL;
        while (isspace((unsigned char)*p))
          p++;
        if (paren && *p == ')')
          p++;
        out_add(&o, def ? " 1 " : " 0 ", 3);
        continue;
      }
      out_add(&o, s, (size_t)(p - s));
      continue;
    }
    out_add(&o, p, 1);
    p++;
  }
  for (int round = 0; round < 8 && o.s; round++) {
    Out n = {0};
    bool changed = false;
    for (const char *p = o.s; *p;) {
      if (ident_start(*p) && (p == o.s || !ident_char(p[-1]))) {
        const char *s = p;
        while (ident_char(*p))
          p++;
        Macro *m = find_macro(ms, s, (size_t)(p - s));
        if (m && !m->function_like) {
          out_add(&n, " (", 2);
          out_add(&n, m->body, strlen(m->body));
          out_add(&n, ") ", 2);
          changed = true;
        } else {
          out_add(&n, s, (size_t)(p - s));
        }
        continue;
      }
      out_add(&n, p, 1);
      p++;
    }
    free(o.s);
    o = n;
    if (!changed)
      break;
  }
  return o.s ? o.s : strdup("0");
}

static bool eval_cond(Macros *ms, const char *text, bool *error) {
  char *x = expand_cond(ms, text);
  if (!x) {
    *error = true;
    return false;
  }
  /* GLSL's "uint(16)" style values: drop the constructor names */
  for (char *p = x; *p; p++)
    if ((!strncmp(p, "uint", 4) || !strncmp(p, "int", 3)) && (p == x || !ident_char(p[-1]))) {
      const size_t n = p[0] == 'u' ? 4 : 3;
      if (p[n] == '(' || isspace((unsigned char)p[n]))
        memset(p, ' ', n);
    }
  Expr e = {x, false};
  long long v = parse_cond(&e);
  skip_ws(&e);
  if (*e.p)
    e.error = true;
  if (e.error)
    *error = true;
  free(x);
  return v != 0;
}

/* ------------------------------------------------- the pass */

/* Replaces integer-literal macros in a line of code. */
static void emit_code(Out *o, Macros *ms, const char *s, size_t n, bool *in_comment) {
  for (size_t i = 0; i < n;) {
    if (*in_comment) {
      if (s[i] == '*' && i + 1 < n && s[i + 1] == '/') {
        out_add(o, s + i, 2);
        i += 2;
        *in_comment = false;
      } else {
        out_add(o, s + i, 1);
        i++;
      }
      continue;
    }
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
      out_add(o, s + i, n - i);
      return;
    }
    if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
      out_add(o, s + i, 2);
      i += 2;
      *in_comment = true;
      continue;
    }
    if (ident_start(s[i]) && (i == 0 || !ident_char(s[i - 1]))) {
      size_t j = i;
      while (j < n && ident_char(s[j]))
        j++;
      Macro *m = find_macro(ms, s + i, j - i);
      if (m && !m->function_like && int_literal(m->body, NULL))
        out_add(o, m->body, strlen(m->body));
      else
        out_add(o, s + i, j - i);
      i = j;
      continue;
    }
    out_add(o, s + i, 1);
    i++;
  }
}

char *dkgl_glsl_preprocess(const char *src, char *err, size_t err_size) {
  Macros *ms = calloc(1, sizeof(*ms));
  if (!ms) {
    snprintf(err, err_size, "out of memory");
    return NULL;
  }
  /* GLSL ES predefined macros */
  define_macro(ms, "GL_ES 1");
  define_macro(ms, "__VERSION__ 320");
  struct {
    bool active;   /* this level's lines are emitted */
    bool taken;    /* a branch of this #if was taken */
    bool parent;   /* the enclosing level is active */
  } stack[PP_MAX_DEPTH];
  int depth = 0;
  bool active = true, in_comment = false, error = false;
  Out o = {0};
  const char *p = src;
  while (*p) {
    /* one logical line (backslash continuations joined for directives) */
    const char *line = p;
    const char *end = p;
    for (;;) {
      while (*end && *end != '\n')
        end++;
      if (end > line && (end[-1] == '\\' || (end[-1] == '\r' && end - 1 > line && end[-2] == '\\')) && *end) {
        end++;
        continue;
      }
      break;
    }
    const char *next = *end ? end + 1 : end;
    size_t newlines = 0;
    for (const char *q = line; q < end; q++)
      newlines += *q == '\n';

    const char *q = line;
    while (q < end && (*q == ' ' || *q == '\t'))
      q++;
    if (!in_comment && q < end && *q == '#') {
      q++;
      while (q < end && (*q == ' ' || *q == '\t'))
        q++;
      const char *kw = q;
      while (q < end && ident_char(*q))
        q++;
      const size_t kwl = (size_t)(q - kw);
      char *rest = clean_text(q, (size_t)(end - q));
      if (!rest) {
        error = true;
        break;
      }
#define KW(s) (kwl == sizeof(s) - 1 && !memcmp(kw, s, kwl))
      bool keep = false;
      if (KW("if") || KW("ifdef") || KW("ifndef")) {
        if (depth >= PP_MAX_DEPTH) {
          snprintf(err, err_size, "#if nesting too deep");
          free(rest);
          error = true;
          break;
        }
        bool cond = false;
        if (active) {
          if (KW("if")) {
            cond = eval_cond(ms, rest, &error);
          } else {
            size_t nl = 0;
            while (ident_char(rest[nl]))
              nl++;
            cond = find_macro(ms, rest, nl) != NULL;
            if (KW("ifndef"))
              cond = !cond;
          }
        }
        stack[depth].parent = active;
        stack[depth].taken = active && cond;
        stack[depth].active = active && cond;
        depth++;
        active = stack[depth - 1].active;
      } else if (KW("elif")) {
        if (!depth) {
          snprintf(err, err_size, "#elif without #if");
          free(rest);
          error = true;
          break;
        }
        bool cond = false;
        if (stack[depth - 1].parent && !stack[depth - 1].taken)
          cond = eval_cond(ms, rest, &error);
        stack[depth - 1].active = cond;
        stack[depth - 1].taken |= cond;
        active = cond;
      } else if (KW("else")) {
        if (!depth) {
          snprintf(err, err_size, "#else without #if");
          free(rest);
          error = true;
          break;
        }
        const bool cond = stack[depth - 1].parent && !stack[depth - 1].taken;
        stack[depth - 1].active = cond;
        stack[depth - 1].taken = true;
        active = cond;
      } else if (KW("endif")) {
        if (!depth) {
          snprintf(err, err_size, "#endif without #if");
          free(rest);
          error = true;
          break;
        }
        depth--;
        active = stack[depth].parent;
      } else if (active) {
        if (KW("define"))
          define_macro(ms, rest);
        else if (KW("undef")) {
          size_t nl = 0;
          while (ident_char(rest[nl]))
            nl++;
          undef_macro(ms, rest, nl);
        }
        keep = true; /* #define, #undef, #version, #extension, #pragma... */
      }
#undef KW
      free(rest);
      if (keep)
        out_add(&o, line, (size_t)(end - line));
      else
        for (size_t k = 0; k < newlines; k++)
          out_add(&o, "\n", 1);
    } else if (active) {
      emit_code(&o, ms, line, (size_t)(end - line), &in_comment);
    } else {
      /* inactive: only the comment state and the line count go through */
      for (const char *c = line; c + 1 < end; c++) {
        if (!in_comment && c[0] == '/' && c[1] == '/')
          break;
        if (!in_comment && c[0] == '/' && c[1] == '*') {
          in_comment = true;
          c++;
        } else if (in_comment && c[0] == '*' && c[1] == '/') {
          in_comment = false;
          c++;
        }
      }
      for (size_t k = 0; k < newlines; k++)
        out_add(&o, "\n", 1);
    }
    if (*end)
      out_add(&o, "\n", 1);
    p = next;
  }
  for (int i = 0; i < ms->n; i++)
    free(ms->m[i].body);
  free(ms);
  if (!error && depth)
    snprintf(err, err_size, "#if without #endif");
  if (error && !err[0])
    snprintf(err, err_size, "bad #if expression");
  if (error || depth || o.oom) {
    if (o.oom && !err[0])
      snprintf(err, err_size, "out of memory");
    free(o.s);
    return NULL;
  }
  return o.s ? o.s : strdup("");
}
