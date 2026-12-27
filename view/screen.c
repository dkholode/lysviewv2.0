/* screen.c - the iPhone's picture, two OpenGL ES 2 textures (brightness and colour), or the browser's, one, drawn over Qt's own drawing.
 *
 * It runs inside Qt's afterRendering signal, with Qt's context current, and leaves every setting as it was. The
 * functions are looked up in the library that the unit's Qt itself uses. None that takes a float is called: the
 * unit's libraries want those in other registers than this compiler puts them. From SensusAuto. */
#include "unit.h"

enum {
  TRIANGLE_STRIP = 5, UNSIGNED_BYTE = 0x1401, FLOAT = 0x1406, RGBA = 0x1908, LUMINANCE = 0x1909, LUMINANCE_ALPHA = 0x190A, TEXTURE_2D = 0x0DE1, LINEAR = 0x2601, CLAMP = 0x812F,
  MAG = 0x2800, MIN = 0x2801, WRAP_S = 0x2802, WRAP_T = 0x2803, BLEND = 0x0BE2, DEPTH = 0x0B71, SCISSOR = 0x0C11, CULL = 0x0B44,
  STENCIL = 0x0B90, VIEWPORT = 0x0BA2, PROGRAM = 0x8B8D, ARRAY_BUFFER = 0x8892, ARRAY_BINDING = 0x8894, TEXTURE0 = 0x84C0,
  ACTIVE = 0x84E0, TEX_BINDING = 0x8069, ATTRIB_ENABLED = 0x8622, FRAGMENT = 0x8B30, VERTEX = 0x8B31, COMPILED = 0x8B81, LINKED = 0x8B82,
  ALIGNMENT = 0x0CF5, SAMPLES = 0x80A9, RENDERER = 0x1F01, EXTENSIONS = 0x1F03
};

#define GL(X) \
  X(unsigned, CreateShader, (unsigned)) X(void, ShaderSource, (unsigned, int, const char *const *, const int *)) \
  X(void, CompileShader, (unsigned)) X(void, GetShaderiv, (unsigned, unsigned, int *)) X(void, GetShaderInfoLog, (unsigned, int, int *, char *)) \
  X(unsigned, CreateProgram, (void)) X(void, AttachShader, (unsigned, unsigned)) X(void, BindAttribLocation, (unsigned, unsigned, const char *)) \
  X(void, LinkProgram, (unsigned)) X(void, GetProgramiv, (unsigned, unsigned, int *)) X(void, UseProgram, (unsigned)) \
  X(int, GetUniformLocation, (unsigned, const char *)) X(void, Uniform1i, (int, int)) X(void, Uniform1fv, (int, int, const float *)) \
  X(void, GenTextures, (int, unsigned *)) X(void, BindTexture, (unsigned, unsigned)) X(void, ActiveTexture, (unsigned)) \
  X(void, TexParameteri, (unsigned, unsigned, int)) X(void, PixelStorei, (unsigned, int)) \
  X(void, TexImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *)) \
  X(void, TexSubImage2D, (unsigned, int, int, int, int, int, unsigned, unsigned, const void *)) \
  X(void, Viewport, (int, int, int, int)) X(void, GetIntegerv, (unsigned, int *)) X(unsigned char, IsEnabled, (unsigned)) \
  X(void, Enable, (unsigned)) X(void, Disable, (unsigned)) X(void, BindBuffer, (unsigned, unsigned)) \
  X(void, GetVertexAttribiv, (unsigned, unsigned, int *)) X(void, EnableVertexAttribArray, (unsigned)) X(void, DisableVertexAttribArray, (unsigned)) \
  X(void, VertexAttribPointer, (unsigned, int, unsigned, unsigned char, int, const void *)) X(void, DrawArrays, (unsigned, int, int)) \
  X(unsigned, GetError, (void)) X(const char *, GetString, (unsigned))
#define X(ret, name, args) static ret (*gl##name) args;
GL(X)
#undef X

static volatile int px, py, pw, ph, pweb;
static int state;                                      /* 0 not set up, 1 ready, -1 it cannot be done */
enum { WEB = 3, TEXTURES };
static unsigned programs[2], web_program, texture[TEXTURES];      /* programs: 1 = the colours are two planes; textures: brightness and colour, or both colours; the last is the browser's */
static int web_w, web_h;
static video_picture tex;                              /* what the textures are made for */
volatile unsigned screen_drawn;

/* Each brightness and each colour is a point of its own. Four in one point of a narrower texture, which the shader takes apart, was tried
 * too: the car itself measured 62 to 65 ms a picture for it, and 30 for this, and the phone sends one every 33. */
typedef struct { u32 n, asking, handing, shown, slow, most; } times;      /* ms: to ask OpenGL how things stand, to hand the picture over, all until it is shown */
static times lately;
static int timing;
static u32 began, asked, handed;

static void add(times *s, u32 all)
{
  s->n++; s->asking += asked; s->handing += handed; s->shown += all;
  if (handed > 25) s->slow++;
  if (all > s->most) s->most = all;
}

void screen_swapped(void)                              /* the window's buffers have been changed. On the thread that draws */
{
  if (!timing) return;
  timing = 0;
  add(&lately, GetTickCount() - began);
  if (lately.n < 200) return;                          /* a short drive should show it too */
  LOG("[screen] %u pictures: %u us to ask, %u us to hand over, %u us in all until shown, %u ms at most; %u took over 25 ms to hand over",
      lately.n, lately.asking * 1000 / lately.n, lately.handing * 1000 / lately.n, lately.shown * 1000 / lately.n, lately.most, lately.slow);
  memset(&lately, 0, sizeof lately);
}

int screen_start(void)
{
  HANDLE dll = LoadLibraryW(L"libGLESv2.dll");
  if (!dll) { LOGE("[screen] libGLESv2.dll cannot be loaded, error %u", GetLastError()); return 0; }
#define X(ret, name, args) if (!(gl##name = GetProcAddressW(dll, L"gl" L## #name))) { LOGE("[screen] no gl%s", #name); return 0; }
  GL(X)
#undef X
  return 1;
}

void screen_place(int x, int y, int w, int h, int web) { pw = 0; px = x; py = y; ph = h; pweb = web; pw = w; }

static const char vertex_text[] =                      /* t: v, where the rows are longer than the picture is wide */
  "attribute highp vec2 p; uniform highp float share; varying highp vec2 v, t;"
  "void main() { v = vec2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5); t = vec2(v.x * share, v.y); gl_Position = vec4(p, 0.0, 1.0); }";

/* PLANAR: the colours are two planes. BT.601, 16 to 235 */
static const char fragment_text[] =
  "uniform sampler2D y; uniform sampler2D c; uniform sampler2D d; varying highp vec2 v, t;\n"
  "void main() {\n"
  "  mediump float l = texture2D(y, t).r;\n"
  "#ifdef PLANAR\n"
  "  mediump vec2 e = vec2(texture2D(c, t).r, texture2D(d, t).r);\n"
  "#else\n"
  "  mediump vec2 e = texture2D(c, t).ra;\n"
  "#endif\n"
  "  l = (l - 0.0627) * 1.1644; e -= 0.502;\n"
  "  gl_FragColor = vec4(l + 1.596 * e.y, l - 0.3918 * e.x - 0.813 * e.y, l + 2.0172 * e.x, 1.0);\n"
  "}\n";

static const char web_fragment[] =                       /* its bytes are blue, green, red, nothing */
  "uniform sampler2D y; varying highp vec2 v, t;"
  "void main() { gl_FragColor = vec4(texture2D(y, v).bgr, 1.0); }";

static unsigned shader(unsigned kind, const char *const *text, int texts)
{
  static char why[256];
  int ok = 0;
  unsigned s = glCreateShader(kind);
  glShaderSource(s, texts, text, 0);
  glCompileShader(s);
  glGetShaderiv(s, COMPILED, &ok);
  if (!ok) { glGetShaderInfoLog(s, sizeof why, 0, why); LOGE("[screen] shader: %s", why); }
  return ok ? s : 0;
}

static unsigned make(const char *const *fragment, int texts)
{
  static const char *const vertex[] = { vertex_text };
  int ok = 0;
  unsigned v = shader(VERTEX, vertex, 1), f = shader(FRAGMENT, fragment, texts);
  if (!v || !f) { LOGE("[screen] a shader does not compile"); return 0; }
  unsigned p = glCreateProgram();
  glAttachShader(p, v);
  glAttachShader(p, f);
  glBindAttribLocation(p, 0, "p");
  glLinkProgram(p);
  glGetProgramiv(p, LINKED, &ok);
  if (!ok) { LOGE("[screen] the shaders do not link"); return 0; }
  glUseProgram(p);
  glUniform1i(glGetUniformLocation(p, "y"), 0);
  glUniform1i(glGetUniformLocation(p, "c"), 1);
  glUniform1i(glGetUniformLocation(p, "d"), 2);
  return p;
}

static int set_up(void)
{
  static const char *const web[] = { web_fragment };
  web_program = make(web, 1);
  glGenTextures(TEXTURES, texture);
  for (int i = 0; i < TEXTURES; i++) {
    glBindTexture(TEXTURE_2D, texture[i]);
    glTexParameteri(TEXTURE_2D, MIN, LINEAR);
    glTexParameteri(TEXTURE_2D, MAG, LINEAR);
    glTexParameteri(TEXTURE_2D, WRAP_S, CLAMP);
    glTexParameteri(TEXTURE_2D, WRAP_T, CLAMP);
  }
  int samples = 0;
  const char *name = glGetString(RENDERER), *e = glGetString(EXTENSIONS);
  glGetIntegerv(SAMPLES, &samples);
  LOG("[screen] set up, %s, %d samples a point, OpenGL error %u", name ? name : "?", samples, glGetError());
  while (e && *e) {
    char part[161];
    int n = 0;
    while (n < 160 && *e) part[n++] = *e++;
    part[n] = 0;
    LOG("[screen] can: %s", part);
  }
  return 1;
}

/* the textures: 0 brightness, 1 colour, 2 the second colour if it is a plane of its own. do_it: MAKE them, FILL them, or only BIND them */
enum { BIND, FILL, MAKE };
static void hand_over(int plane, const video_picture *p, int do_it)
{
  int pairs = plane && !p->v, row = plane ? p->uv_row : p->row, w = pairs ? row / 2 : row, h = plane ? p->h / 2 : p->h;
  unsigned form = pairs ? LUMINANCE_ALPHA : LUMINANCE;
  glActiveTexture(TEXTURE0 + (unsigned)plane);
  glBindTexture(TEXTURE_2D, texture[plane]);
  if (do_it == MAKE) glTexImage2D(TEXTURE_2D, 0, (int)form, w, h, 0, form, UNSIGNED_BYTE, 0);
  if (do_it == FILL) glTexSubImage2D(TEXTURE_2D, 0, 0, 0, w, h, form, UNSIGNED_BYTE, plane ? plane == 2 ? p->v : p->u : p->y);
}

void screen_draw(void)
{
  static const float corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
  static const unsigned switches[] = { BLEND, DEPTH, SCISSOR, CULL, STENCIL };
  int w = pw, h = ph, cw = 0, ch = 0, view[4], prog, buffer, unit, bound[3], attrib, align;
  unsigned char on[5];
  static video_picture p;
  timing = 0;
  if (state < 0 || w <= 0 || h <= 0) return;
  int web = pweb;
  const u32 *page = web ? web_take(&cw, &ch, &p.fresh) : 0;
  if (web ? !page || cw != w || ch != h : !video_take(&p)) return;      /* the page's place has just changed: its next picture fits */
  u32 t = GetTickCount();

  glGetIntegerv(VIEWPORT, view);
  glGetIntegerv(PROGRAM, &prog);
  glGetIntegerv(ARRAY_BINDING, &buffer);
  glGetIntegerv(ACTIVE, &unit);
  glGetIntegerv(ALIGNMENT, &align);
  for (unsigned i = 3; i--; ) { glActiveTexture(TEXTURE0 + i); glGetIntegerv(TEX_BINDING, &bound[i]); }
  glGetVertexAttribiv(0, ATTRIB_ENABLED, &attrib);
  for (int i = 0; i < 5; i++) if ((on[i] = glIsEnabled(switches[i]))) glDisable(switches[i]);

  asked = GetTickCount() - t;

  int first = !state;
  if (first) state = set_up();
  if (state > 0 && (!web || web_program)) {
    glPixelStorei(ALIGNMENT, 4);
    if (web) {
      glUseProgram(web_program);
      glBindTexture(TEXTURE_2D, texture[WEB]);
      if (cw != web_w || ch != web_h) glTexImage2D(TEXTURE_2D, 0, RGBA, cw, ch, 0, RGBA, UNSIGNED_BYTE, page);
      else if (p.fresh) glTexSubImage2D(TEXTURE_2D, 0, 0, 0, cw, ch, RGBA, UNSIGNED_BYTE, page);
      web_w = cw; web_h = ch;
      web_taken();
    } else {
      static const char *const text[] = { "#define PLANAR\n", fragment_text };
      int planes = p.v ? 3 : 2, planar = p.v != 0;
      if (!programs[planar] && !(programs[planar] = make(text + !planar, 1 + planar))) state = -1;
      if (p.w != tex.w || p.h != tex.h || p.row != tex.row || p.uv_row != tex.uv_row || !p.v != !tex.v) {
        p.fresh = 1;
        for (int i = 0; i < 16 && glGetError(); i++) ;
        for (int c = 0; c < planes; c++) hand_over(c, &p, MAKE);
        LOG("[screen] textures for %dx%d in rows of %d, %d planes: OpenGL error %u", p.w, p.h, p.row, planes, glGetError());
        tex = p;
      }
      float share = (float)p.w / (float)p.row;
      glUseProgram(programs[planar]);
      glUniform1fv(glGetUniformLocation(programs[planar], "share"), 1, &share);
      for (int c = planes; c--; ) hand_over(c, &p, p.fresh ? FILL : BIND);
    }
    handed = GetTickCount() - t - asked;
    glViewport(px, view[3] - py - h, w, h);            /* OpenGL counts from the bottom */
    glBindBuffer(ARRAY_BUFFER, 0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, FLOAT, 0, 0, corners);
    glDrawArrays(TRIANGLE_STRIP, 0, 4);
    if (p.fresh && !web) screen_drawn++;
    if (first) LOG("[screen] first picture drawn at %d,%d %dx%d, window %dx%d, OpenGL error %u", px, py, w, h, view[2], view[3], glGetError());
  }

  if (!attrib) glDisableVertexAttribArray(0);
  for (int i = 0; i < 5; i++) if (on[i]) glEnable(switches[i]);
  glPixelStorei(ALIGNMENT, align);
  for (unsigned i = 3; i--; ) { glActiveTexture(TEXTURE0 + i); glBindTexture(TEXTURE_2D, (unsigned)bound[i]); }
  glActiveTexture((unsigned)unit);
  glBindBuffer(ARRAY_BUFFER, (unsigned)buffer);
  glUseProgram((unsigned)prog);
  glViewport(view[0], view[1], view[2], view[3]);
  if (p.fresh && !web && !first) { began = t; timing = state > 0; }
}
