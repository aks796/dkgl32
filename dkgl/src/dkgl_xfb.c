/* dkgl_xfb.c -- transform feedback, emulated with a storage buffer
 *
 * deko3d has no transform feedback API. Godot's GLES3 renderer runs its
 * GPU particles (and 2D skeletons) as vertex shaders whose outputs are
 * captured into a buffer with GL_RASTERIZER_DISCARD on. Here such a
 * program's vertex shader is rebuilt at link time so that, after the
 * original main(), it writes every captured varying (interleaved, tightly
 * packed, in glTransformFeedbackVaryings order) into a std430 storage
 * buffer at binding 0 -- the buffer bound to GL_TRANSFORM_FEEDBACK_BUFFER,
 * offset to where the capture is at. Only GL_INTERLEAVED_ATTRIBS, one
 * buffer, and glDrawArrays while capturing (all Godot uses).
 */
#include "dkgl.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util.h"

/* ------------------------------------------------------- shader patch */

/* Overloads that write a value's 32-bit components and return the next
 * offset (_put), or only count them (_size): the patch needs no types. */
static const char xfb_helpers[] =
    "layout(std430, binding = 0) buffer DkglXfb { highp uint dkgl_xfb[]; };\n"
    "uint dkgl_xfb_put(uint o, highp float v) { dkgl_xfb[o] = floatBitsToUint(v); return o + 1u; }\n"
    "uint dkgl_xfb_put(uint o, highp vec2 v) { for (int i = 0; i < 2; i++) dkgl_xfb[o + uint(i)] = floatBitsToUint(v[i]); return o + 2u; }\n"
    "uint dkgl_xfb_put(uint o, highp vec3 v) { for (int i = 0; i < 3; i++) dkgl_xfb[o + uint(i)] = floatBitsToUint(v[i]); return o + 3u; }\n"
    "uint dkgl_xfb_put(uint o, highp vec4 v) { for (int i = 0; i < 4; i++) dkgl_xfb[o + uint(i)] = floatBitsToUint(v[i]); return o + 4u; }\n"
    "uint dkgl_xfb_put(uint o, highp int v) { dkgl_xfb[o] = uint(v); return o + 1u; }\n"
    "uint dkgl_xfb_put(uint o, highp ivec2 v) { for (int i = 0; i < 2; i++) dkgl_xfb[o + uint(i)] = uint(v[i]); return o + 2u; }\n"
    "uint dkgl_xfb_put(uint o, highp ivec3 v) { for (int i = 0; i < 3; i++) dkgl_xfb[o + uint(i)] = uint(v[i]); return o + 3u; }\n"
    "uint dkgl_xfb_put(uint o, highp ivec4 v) { for (int i = 0; i < 4; i++) dkgl_xfb[o + uint(i)] = uint(v[i]); return o + 4u; }\n"
    "uint dkgl_xfb_put(uint o, highp uint v) { dkgl_xfb[o] = v; return o + 1u; }\n"
    "uint dkgl_xfb_put(uint o, highp uvec2 v) { for (int i = 0; i < 2; i++) dkgl_xfb[o + uint(i)] = v[i]; return o + 2u; }\n"
    "uint dkgl_xfb_put(uint o, highp uvec3 v) { for (int i = 0; i < 3; i++) dkgl_xfb[o + uint(i)] = v[i]; return o + 3u; }\n"
    "uint dkgl_xfb_put(uint o, highp uvec4 v) { for (int i = 0; i < 4; i++) dkgl_xfb[o + uint(i)] = v[i]; return o + 4u; }\n"
    "uint dkgl_xfb_size(uint o, highp float v) { return o + 1u; }\n"
    "uint dkgl_xfb_size(uint o, highp vec2 v) { return o + 2u; }\n"
    "uint dkgl_xfb_size(uint o, highp vec3 v) { return o + 3u; }\n"
    "uint dkgl_xfb_size(uint o, highp vec4 v) { return o + 4u; }\n"
    "uint dkgl_xfb_size(uint o, highp int v) { return o + 1u; }\n"
    "uint dkgl_xfb_size(uint o, highp ivec2 v) { return o + 2u; }\n"
    "uint dkgl_xfb_size(uint o, highp ivec3 v) { return o + 3u; }\n"
    "uint dkgl_xfb_size(uint o, highp ivec4 v) { return o + 4u; }\n"
    "uint dkgl_xfb_size(uint o, highp uint v) { return o + 1u; }\n"
    "uint dkgl_xfb_size(uint o, highp uvec2 v) { return o + 2u; }\n"
    "uint dkgl_xfb_size(uint o, highp uvec3 v) { return o + 3u; }\n"
    "uint dkgl_xfb_size(uint o, highp uvec4 v) { return o + 4u; }\n";

typedef struct {
  char *s;
  size_t len, cap;
} Buf;

static bool buf_add(Buf *b, const char *s, size_t n) {
  if (b->len + n + 1 > b->cap) {
    size_t cap = b->cap ? b->cap * 2 : 4096;
    while (cap < b->len + n + 1)
      cap *= 2;
    char *p = realloc(b->s, cap);
    if (!p)
      return false;
    b->s = p;
    b->cap = cap;
  }
  memcpy(b->s + b->len, s, n);
  b->len += n;
  b->s[b->len] = '\0';
  return true;
}

static bool buf_str(Buf *b, const char *s) { return buf_add(b, s, strlen(s)); }

static bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* Offset of "void main(" (the definition), or -1. Skips comments. */
static long find_main(const char *src) {
  const size_t n = strlen(src);
  for (size_t i = 0; i + 4 < n; i++) {
    if (src[i] == '/' && src[i + 1] == '/') {
      while (i < n && src[i] != '\n')
        i++;
      continue;
    }
    if (src[i] == '/' && src[i + 1] == '*') {
      const char *end = strstr(src + i + 2, "*/");
      if (!end)
        return -1;
      i = (size_t)(end - src) + 1;
      continue;
    }
    if (strncmp(src + i, "main", 4) || (i && ident_char(src[i - 1])) || ident_char(src[i + 4]))
      continue;
    size_t j = i + 4;
    while (j < n && isspace((unsigned char)src[j]))
      j++;
    if (j >= n || src[j] != '(')
      continue;
    long k = (long)i - 1;
    while (k >= 0 && isspace((unsigned char)src[k]))
      k--;
    if (k >= 3 && !strncmp(src + k - 3, "void", 4) && (k < 4 || !ident_char(src[k - 4])))
      return (long)i;
  }
  return -1;
}

/* Where the helpers go: after the #version line and the #extension lines
 * that follow it (directives must come before declarations). */
static size_t preamble_end(const char *src) {
  size_t i = 0;
  const char *v = strstr(src, "#version");
  if (v) {
    i = (size_t)(v - src);
    while (src[i] && src[i] != '\n')
      i++;
    if (src[i])
      i++;
  }
  for (;;) {
    size_t j = i;
    while (src[j] == ' ' || src[j] == '\t')
      j++;
    if (src[j] == '\n') {
      i = j + 1;
      continue;
    }
    if (!strncmp(src + j, "#extension", 10)) {
      while (src[j] && src[j] != '\n')
        j++;
      i = src[j] ? j + 1 : j;
      continue;
    }
    return i;
  }
}

char *dkgl_xfb_patch(const char *src, const char *const *names, int count,
                     char *err, size_t err_size) {
  const long main_at = find_main(src);
  if (main_at < 0) {
    snprintf(err, err_size, "transform feedback: no main() in the vertex shader");
    return NULL;
  }
  const size_t pre = preamble_end(src);
  if ((long)pre > main_at) {
    snprintf(err, err_size, "transform feedback: main() before the preamble ends");
    return NULL;
  }
  Buf b = {0};
  bool ok = buf_add(&b, src, pre) && buf_str(&b, xfb_helpers) &&
            buf_add(&b, src + pre, (size_t)main_at - pre) &&
            buf_str(&b, "dkgl_xfb_main") && buf_str(&b, src + main_at + 4) &&
            buf_str(&b, "\nvoid main() {\n  dkgl_xfb_main();\n  uint s = 0u;\n");
  for (int i = 0; ok && i < count; i++)
    ok = buf_str(&b, "  s = dkgl_xfb_size(s, ") && buf_str(&b, names[i]) && buf_str(&b, ");\n");
  ok = ok && buf_str(&b, "  uint o = uint(gl_VertexID) * s;\n");
  for (int i = 0; ok && i < count; i++)
    ok = buf_str(&b, "  o = dkgl_xfb_put(o, ") && buf_str(&b, names[i]) && buf_str(&b, ");\n");
  ok = ok && buf_str(&b, "}\n");
  if (!ok) {
    free(b.s);
    snprintf(err, err_size, "transform feedback: out of memory");
    return NULL;
  }
  return b.s;
}

/* Bytes per captured vertex, from the varyings' declarations (only for the
 * offset of a second draw inside one capture; 0 = unknown). */
uint32_t dkgl_xfb_stride(const char *src, const char *const *names, int count) {
  static const struct {
    const char *type;
    uint32_t words;
  } types[] = {
      {"float", 1}, {"vec2", 2}, {"vec3", 3}, {"vec4", 4}, {"int", 1},
      {"ivec2", 2}, {"ivec3", 3}, {"ivec4", 4}, {"uint", 1}, {"uvec2", 2},
      {"uvec3", 3}, {"uvec4", 4},
  };
  uint32_t total = 0;
  for (int v = 0; v < count; v++) {
    const size_t nl = strlen(names[v]);
    uint32_t words = 0;
    for (const char *p = strstr(src, names[v]); p && !words; p = strstr(p + 1, names[v])) {
      if ((p > src && ident_char(p[-1])) || ident_char(p[nl]))
        continue;
      /* the word before the name is its type: "out highp vec4 name;" */
      const char *q = p - 1;
      while (q > src && isspace((unsigned char)*q))
        q--;
      const char *e = q + 1;
      while (q > src && ident_char(q[-1]))
        q--;
      char type[32];
      const size_t tl = (size_t)(e - q);
      if (!tl || tl >= sizeof(type))
        continue;
      memcpy(type, q, tl);
      type[tl] = '\0';
      /* a macro type (Godot's skeleton shader: VFORMAT) */
      char def[64];
      snprintf(def, sizeof(def), "#define %s ", type);
      const char *d = strstr(src, def);
      if (d) {
        d += strlen(def);
        while (*d == ' ')
          d++;
        size_t k = 0;
        while (ident_char(d[k]) && k + 1 < sizeof(type)) {
          type[k] = d[k];
          k++;
        }
        type[k] = '\0';
      }
      for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++)
        if (!strcmp(type, types[t].type))
          words = types[t].words;
    }
    if (!words)
      return 0;
    total += words;
  }
  return total * 4;
}

/* ------------------------------------------------------- GL entry points */

void glTransformFeedbackVaryings(GLuint program, GLsizei count,
                                 const GLchar *const *varyings,
                                 GLenum bufferMode) {
  DKGL_LOCK();
  DkglProgram *prog = dkgl_program(program);
  if (!prog || count < 0 || count > DKGL_XFB_VARYINGS) {
    if (dkgl_ctx())
      DKGL_ERROR(dkgl_ctx(), GL_INVALID_VALUE);
    DKGL_UNLOCK();
    return;
  }
  if (bufferMode != GL_INTERLEAVED_ATTRIBS && count)
    dkgl_log_once("glTransformFeedbackVaryings: only GL_INTERLEAVED_ATTRIBS is supported");
  for (int i = 0; i < prog->xfb_count; i++)
    free(prog->xfb_names[i]);
  prog->xfb_count = 0;
  for (int i = 0; i < count; i++)
    if ((prog->xfb_names[prog->xfb_count] = strdup(varyings[i])))
      prog->xfb_count++;
  DKGL_UNLOCK();
}

void glBeginTransformFeedback(GLenum primitiveMode) {
  DKGL_LOCK();
  DkglContext *ctx = dkgl_ctx();
  if (ctx) {
    if (primitiveMode != GL_POINTS)
      dkgl_log_once("glBeginTransformFeedback: only GL_POINTS is supported");
    ctx->xfb_active = true;
    ctx->xfb_captured = 0;
  }
  DKGL_UNLOCK();
}

void glEndTransformFeedback(void) {
  DKGL_LOCK();
  DkglContext *ctx = dkgl_ctx();
  if (ctx && ctx->xfb_active) {
    ctx->xfb_active = false;
    /* the captured data is read next as vertex/instance data */
    if (dkg.initialized && ctx->xfb_captured)
      dkCmdBufBarrier(dkgl_cmd(), DkBarrier_Primitives,
                      DkInvalidateFlags_Shader | DkInvalidateFlags_L2Cache);
  }
  DKGL_UNLOCK();
}

void glPauseTransformFeedback(void) {}
void glResumeTransformFeedback(void) {}

/* Binds the capture target for a glDrawArrays(first, count) of a program
 * with captured varyings; false = drop the draw. (DKGL_LOCK held.) */
bool dkgl_xfb_bind(DkglContext *ctx, DkglProgram *prog, DkCmdBuf cmd,
                   GLint first, GLsizei count) {
  if (!ctx->xfb_active) {
    if (debug_rate_limit("xfb", "draw without capture", 4))
      debugPrintf("dkgl: program %u (transform feedback) drawn outside a capture: dropped\n",
                  prog->name);
    return false;
  }
  DkglBuffer *buf = dkgl_buffer(ctx->xfb_buffer, false);
  if (!buf || !buf->mem.node) {
    if (debug_rate_limit("xfb", "no buffer", 4))
      debugPrintf("dkgl: transform feedback without a buffer: dropped\n");
    return false;
  }
  if (ctx->xfb_captured && !prog->xfb_stride) {
    if (debug_rate_limit("xfb", "stride", 4))
      debugPrintf("dkgl: program %u: second draw in one capture with an unknown stride\n",
                  prog->name);
  }
  /* gl_VertexID counts from first: the base goes back first vertices so
   * the draw's first vertex lands where the capture is at */
  const int64_t at = (int64_t)ctx->xfb_offset +
                     (int64_t)ctx->xfb_captured * prog->xfb_stride -
                     (int64_t)first * prog->xfb_stride;
  int64_t end = ctx->xfb_size > 0 ? (int64_t)ctx->xfb_offset + ctx->xfb_size
                                   : (int64_t)buf->size;
  if (end > (int64_t)buf->size)
    end = (int64_t)buf->size;
  if (at < 0 || at >= end || (at & 15)) {
    if (debug_rate_limit("xfb", "range", 4))
      debugPrintf("dkgl: transform feedback range %lld..%lld of buffer %u (%u bytes) unusable: dropped\n",
                  (long long)at, (long long)end, buf->name, buf->size);
    return false;
  }
  dkCmdBufBindStorageBuffer(cmd, DkStage_Vertex, 0, dkgl_gpu(&buf->mem) + (uint64_t)at,
                            (uint32_t)(end - at));
  dkgl_buffer_used(buf);
  ctx->xfb_captured += (uint32_t)count;
  return true;
}

/* ------------------------------------------- transform feedback objects
 *
 * glGenTransformFeedbacks and friends (Unity's GPU skinning makes one and
 * binds it around each capture). An object holds what binding 0 of
 * GL_TRANSFORM_FEEDBACK_BUFFER holds; binding another object swaps that in
 * and out of the context. Object 0 is the default one. (DKGL_LOCK held in
 * the helpers.) */

typedef struct {
  GLuint name;
  GLuint buffer;
  GLintptr offset;
  GLsizeiptr size;
} XfbObject;

static XfbObject *xfb_objects; /* [0] = the default object */
static int xfb_num, xfb_cap;
static GLuint xfb_next_name = 1;

static bool xfb_reserve(int n) {
  if (n <= xfb_cap)
    return true;
  int cap = xfb_cap ? xfb_cap * 2 : 16;
  while (cap < n)
    cap *= 2;
  XfbObject *o = realloc(xfb_objects, (size_t)cap * sizeof(*o));
  if (!o)
    return false;
  xfb_objects = o;
  xfb_cap = cap;
  return true;
}

/* The object's index, or -1. */
static int xfb_find(GLuint name) {
  if (!xfb_num) {
    if (!xfb_reserve(1))
      return -1;
    xfb_objects[0] = (XfbObject){0};
    xfb_num = 1;
  }
  for (int i = 0; i < xfb_num; i++)
    if (xfb_objects[i].name == name)
      return i;
  return -1;
}

/* Puts the context's binding into its object and object `to`'s into it. */
static void xfb_switch(DkglContext *ctx, int to) {
  const int from = xfb_find(ctx->xfb_object);
  if (from >= 0) {
    xfb_objects[from].buffer = ctx->xfb_buffer;
    xfb_objects[from].offset = ctx->xfb_offset;
    xfb_objects[from].size = ctx->xfb_size;
  }
  ctx->xfb_buffer = xfb_objects[to].buffer;
  ctx->xfb_offset = xfb_objects[to].offset;
  ctx->xfb_size = xfb_objects[to].size;
  ctx->xfb_object = xfb_objects[to].name;
}

void glGenTransformFeedbacks(GLsizei n, GLuint *ids) {
  DKGL_LOCK();
  if (n < 0) {
    if (dkgl_ctx())
      DKGL_ERROR(dkgl_ctx(), GL_INVALID_VALUE);
    DKGL_UNLOCK();
    return;
  }
  for (GLsizei i = 0; i < n; i++) {
    ids[i] = 0;
    if (xfb_find(0) < 0 || !xfb_reserve(xfb_num + 1))
      break;
    while (!xfb_next_name || xfb_find(xfb_next_name) >= 0)
      xfb_next_name++;
    xfb_objects[xfb_num++] = (XfbObject){.name = xfb_next_name, .size = -1};
    ids[i] = xfb_next_name++;
  }
  DKGL_UNLOCK();
}

void glDeleteTransformFeedbacks(GLsizei n, const GLuint *ids) {
  DKGL_LOCK();
  DkglContext *ctx = dkgl_ctx();
  for (GLsizei i = 0; n > 0 && i < n; i++) {
    const int k = ids[i] ? xfb_find(ids[i]) : -1;
    if (k < 0)
      continue;
    if (ctx && ctx->xfb_object == ids[i]) {
      if (ctx->xfb_active) {
        DKGL_ERROR(ctx, GL_INVALID_OPERATION);
        continue;
      }
      xfb_switch(ctx, 0);
    }
    xfb_objects[k] = xfb_objects[--xfb_num];
  }
  DKGL_UNLOCK();
}

void glBindTransformFeedback(GLenum target, GLuint id) {
  DKGL_LOCK();
  DkglContext *ctx = dkgl_ctx();
  if (ctx) {
    const int k = xfb_find(id);
    if (target != GL_TRANSFORM_FEEDBACK)
      DKGL_ERROR(ctx, GL_INVALID_ENUM);
    else if (k < 0 || ctx->xfb_active)
      DKGL_ERROR(ctx, GL_INVALID_OPERATION);
    else if (id != ctx->xfb_object)
      xfb_switch(ctx, k);
  }
  DKGL_UNLOCK();
}

GLboolean glIsTransformFeedback(GLuint id) {
  DKGL_LOCK();
  const GLboolean is = id && xfb_find(id) >= 0;
  DKGL_UNLOCK();
  return is;
}

/* A captured varying's GL type, from its declaration in `src`. */
static GLenum varying_type(const char *src, const char *name) {
  static const struct {
    const char *type;
    GLenum gl;
  } types[] = {
      {"float", GL_FLOAT}, {"vec2", GL_FLOAT_VEC2}, {"vec3", GL_FLOAT_VEC3},
      {"vec4", GL_FLOAT_VEC4}, {"int", GL_INT}, {"ivec2", GL_INT_VEC2},
      {"ivec3", GL_INT_VEC3}, {"ivec4", GL_INT_VEC4}, {"uint", GL_UNSIGNED_INT},
      {"uvec2", GL_UNSIGNED_INT_VEC2}, {"uvec3", GL_UNSIGNED_INT_VEC3},
      {"uvec4", GL_UNSIGNED_INT_VEC4}, {"mat2", GL_FLOAT_MAT2},
      {"mat3", GL_FLOAT_MAT3}, {"mat4", GL_FLOAT_MAT4},
  };
  const size_t nl = strlen(name);
  for (const char *p = src ? strstr(src, name) : NULL; p; p = strstr(p + 1, name)) {
    if ((p > src && ident_char(p[-1])) || ident_char(p[nl]))
      continue;
    const char *q = p - 1;
    while (q > src && isspace((unsigned char)*q))
      q--;
    const char *e = q + 1;
    while (q > src && ident_char(q[-1]))
      q--;
    for (size_t t = 0; t < sizeof(types) / sizeof(types[0]); t++)
      if ((size_t)(e - q) == strlen(types[t].type) && !strncmp(q, types[t].type, (size_t)(e - q)))
        return types[t].gl;
  }
  return GL_FLOAT_VEC4;
}

void glGetTransformFeedbackVarying(GLuint program, GLuint index, GLsizei bufSize,
                                   GLsizei *length, GLsizei *size, GLenum *type,
                                   GLchar *name) {
  DKGL_LOCK();
  DkglProgram *prog = dkgl_program(program);
  if (!prog || index >= (GLuint)prog->xfb_count) {
    if (dkgl_ctx())
      DKGL_ERROR(dkgl_ctx(), GL_INVALID_VALUE);
    DKGL_UNLOCK();
    return;
  }
  const char *vname = prog->xfb_names[index];
  if (name && bufSize > 0) {
    size_t n = strlen(vname);
    if (n > (size_t)bufSize - 1)
      n = (size_t)bufSize - 1;
    memcpy(name, vname, n);
    name[n] = '\0';
    if (length)
      *length = (GLsizei)n;
  } else if (length) {
    *length = 0;
  }
  if (size)
    *size = 1;
  if (type) {
    const char *src = NULL;
    for (int i = 0; i < prog->num_shaders && !src; i++) {
      const DkglShader *sh = dkgl_shader(prog->shaders[i]);
      if (sh && sh->type == GL_VERTEX_SHADER)
        src = sh->source;
    }
    *type = varying_type(src, vname);
  }
  DKGL_UNLOCK();
}
