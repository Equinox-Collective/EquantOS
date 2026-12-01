/*
 * Static GLX-over-OSMesa + OpenAL + X11-ext stubs for LWJGL 2.9.3 on EquantOS.
 * Replaces extgl_glx.c and linux_al.c so LWJGL links 100% statically.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/xf86vmode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "extgl_glx.h"
#include "extal.h"
#include "common_tools.h"

/* Forward-declare OSMesa API to avoid Mesa glext.h vs LWJGL extgl.h typedef clash */
typedef struct osmesa_context *OSMesaContext;
#define OSMESA_BGRA 0x1
#define OSMESA_Y_UP 0x11
#define GL_UNSIGNED_BYTE 0x1401
extern void glFinish(void);
extern OSMesaContext OSMesaCreateContextExt(GLenum format, GLint depthBits, GLint stencilBits, GLint accumBits, OSMesaContext sharelist);
extern void OSMesaDestroyContext(OSMesaContext ctx);
extern GLboolean OSMesaMakeCurrent(OSMesaContext ctx, void *buffer, GLenum type, GLsizei width, GLsizei height);
extern void OSMesaPixelStore(GLint pname, GLint value);
extern void *OSMesaGetProcAddress(const char *funcName);

/* ---------- GLX function pointers expected by LWJGL ---------- */
glXGetFBConfigsPROC lwjgl_glXGetFBConfigs = NULL;
glXChooseFBConfigPROC lwjgl_glXChooseFBConfig = NULL;
glXGetFBConfigAttribPROC lwjgl_glXGetFBConfigAttrib = NULL;
glXGetVisualFromFBConfigPROC lwjgl_glXGetVisualFromFBConfig = NULL;
glXCreateWindowPROC lwjgl_glXCreateWindow = NULL;
glXDestroyWindowPROC lwjgl_glXDestroyWindow = NULL;
glXCreatePixmapPROC lwjgl_glXCreatePixmap = NULL;
glXDestroyPixmapPROC lwjgl_glXDestroyPixmap = NULL;
glXCreatePbufferPROC lwjgl_glXCreatePbuffer = NULL;
glXDestroyPbufferPROC lwjgl_glXDestroyPbuffer = NULL;
glXQueryDrawablePROC lwjgl_glXQueryDrawable = NULL;
glXCreateNewContextPROC lwjgl_glXCreateNewContext = NULL;
glXMakeContextCurrentPROC lwjgl_glXMakeContextCurrent = NULL;
glXGetCurrentReadDrawablePROC lwjgl_glXGetCurrentReadDrawable = NULL;
glXGetCurrentDisplayPROC lwjgl_glXGetCurrentDisplay = NULL;
glXQueryContextPROC lwjgl_glXQueryContext = NULL;
glXSelectEventPROC lwjgl_glXSelectEvent = NULL;
glXGetSelectedEventPROC lwjgl_glXGetSelectedEvent = NULL;
glXChooseVisualPROC lwjgl_glXChooseVisual = NULL;
glXCopyContextPROC lwjgl_glXCopyContext = NULL;
glXCreateContextPROC lwjgl_glXCreateContext = NULL;
glXCreateGLXPixmapPROC lwjgl_glXCreateGLXPixmap = NULL;
glXDestroyContextPROC lwjgl_glXDestroyContext = NULL;
glXDestroyGLXPixmapPROC lwjgl_glXDestroyGLXPixmap = NULL;
glXGetConfigPROC lwjgl_glXGetConfig = NULL;
glXGetCurrentContextPROC lwjgl_glXGetCurrentContext = NULL;
glXGetCurrentDrawablePROC lwjgl_glXGetCurrentDrawable = NULL;
glXIsDirectPROC lwjgl_glXIsDirect = NULL;
glXMakeCurrentPROC lwjgl_glXMakeCurrent = NULL;
glXQueryExtensionPROC lwjgl_glXQueryExtension = NULL;
glXQueryVersionPROC lwjgl_glXQueryVersion = NULL;
glXSwapBuffersPROC lwjgl_glXSwapBuffers = NULL;
glXUseXFontPROC lwjgl_glXUseXFont = NULL;
glXWaitGLPROC lwjgl_glXWaitGL = NULL;
glXWaitXPROC lwjgl_glXWaitX = NULL;
glXGetClientStringPROC lwjgl_glXGetClientString = NULL;
glXQueryServerStringPROC lwjgl_glXQueryServerString = NULL;
glXQueryExtensionsStringPROC lwjgl_glXQueryExtensionsString = NULL;
glXSwapIntervalSGIPROC lwjgl_glXSwapIntervalSGI = NULL;
glXSwapIntervalEXTPROC lwjgl_glXSwapIntervalEXT = NULL;
glXCreateContextAttribsARBPROC lwjgl_glXCreateContextAttribsARB = NULL;
glXEnumerateVideoDevicesNVPROC lwjgl_glXEnumerateVideoDevicesNV = NULL;
glXBindVideoDeviceNVPROC lwjgl_glXBindVideoDeviceNV = NULL;
glXBindVideoCaptureDeviceNVPROC lwjgl_glXBindVideoCaptureDeviceNV = NULL;
glXEnumerateVideoCaptureDevicesNVPROC lwjgl_glXEnumerateVideoCaptureDevicesNV = NULL;
glXLockVideoCaptureDeviceNVPROC lwjgl_glXLockVideoCaptureDeviceNV = NULL;
glXQueryVideoCaptureDeviceNVPROC lwjgl_glXQueryVideoCaptureDeviceNV = NULL;
glXReleaseVideoCaptureDeviceNVPROC lwjgl_glXReleaseVideoCaptureDeviceNV = NULL;

/* ---------- OSMesa-backed GLX state ---------- */
typedef struct {
    OSMesaContext osmesa;
    Display *dpy;
    GLXDrawable drawable;
    uint32_t *fb;
    int width;
    int height;
    XImage *ximg;
    GC gc;
} eq_glx_ctx_t;

static eq_glx_ctx_t *g_cur_ctx = NULL;
static GLXFBConfig g_dummy_fbconfig = (GLXFBConfig)(uintptr_t)0x1;

static Bool eq_glXQueryExtension(Display *dpy, int *err, int *ev) {
    (void)dpy;
    if (err) *err = 0;
    if (ev) *ev = 0;
    return True;
}

static Bool eq_glXQueryVersion(Display *dpy, int *maj, int *min) {
    (void)dpy;
    if (maj) *maj = 1;
    if (min) *min = 4;
    return True;
}

static const char *eq_glXQueryExtensionsString(Display *dpy, int screen) {
    (void)dpy; (void)screen;
    return "GLX_ARB_get_proc_address";
}

static const char *eq_glXGetClientString(Display *dpy, int name) {
    (void)dpy; (void)name;
    return "EquantOS OSMesa GLX";
}

static const char *eq_glXQueryServerString(Display *dpy, int screen, int name) {
    (void)dpy; (void)screen; (void)name;
    return "EquantOS OSMesa GLX";
}

static XVisualInfo *eq_glXChooseVisual(Display *dpy, int screen, int *attribList) {
    (void)attribList;
    XVisualInfo vinfo_tmpl = {0};
    vinfo_tmpl.screen = screen;
    vinfo_tmpl.depth = 24;
    vinfo_tmpl.class = TrueColor;
    int n = 0;
    return XGetVisualInfo(dpy, VisualScreenMask | VisualDepthMask | VisualClassMask, &vinfo_tmpl, &n);
}

static GLXFBConfig *eq_glXChooseFBConfig(Display *dpy, int screen, const int *attrib_list, int *nelements) {
    (void)dpy; (void)screen; (void)attrib_list;
    GLXFBConfig *arr = malloc(sizeof(GLXFBConfig));
    if (!arr) { if (nelements) *nelements = 0; return NULL; }
    arr[0] = g_dummy_fbconfig;
    if (nelements) *nelements = 1;
    return arr;
}

static GLXFBConfig *eq_glXGetFBConfigs(Display *dpy, int screen, int *nelements) {
    return eq_glXChooseFBConfig(dpy, screen, NULL, nelements);
}

static int eq_glXGetFBConfigAttrib(Display *dpy, GLXFBConfig config, int attribute, int *value) {
    (void)dpy; (void)config;
    if (!value) return 0;
    switch (attribute) {
        case GLX_FBCONFIG_ID: *value = 1; break;
        case GLX_BUFFER_SIZE: *value = 32; break;
        case GLX_RED_SIZE: *value = 8; break;
        case GLX_GREEN_SIZE: *value = 8; break;
        case GLX_BLUE_SIZE: *value = 8; break;
        case GLX_ALPHA_SIZE: *value = 8; break;
        case GLX_DEPTH_SIZE: *value = 24; break;
        case GLX_STENCIL_SIZE: *value = 8; break;
        case GLX_DOUBLEBUFFER: *value = True; break;
        case GLX_RENDER_TYPE: *value = GLX_RGBA_BIT; break;
        case GLX_DRAWABLE_TYPE: *value = GLX_WINDOW_BIT | GLX_PIXMAP_BIT | GLX_PBUFFER_BIT; break;
        case GLX_X_RENDERABLE: *value = True; break;
        case GLX_X_VISUAL_TYPE: *value = GLX_TRUE_COLOR; break;
        case GLX_CONFIG_CAVEAT: *value = GLX_NONE; break;
        case 100000: /* GLX_SAMPLE_BUFFERS */ *value = 0; break;
        case 100001: /* GLX_SAMPLES */ *value = 0; break;
        default: *value = 0; break;
    }
    return 0;
}

static XVisualInfo *eq_glXGetVisualFromFBConfig(Display *dpy, GLXFBConfig config) {
    (void)config;
    return eq_glXChooseVisual(dpy, DefaultScreen(dpy), NULL);
}

static int eq_glXGetConfig(Display *dpy, XVisualInfo *vis, int attrib, int *value) {
    (void)vis;
    return eq_glXGetFBConfigAttrib(dpy, g_dummy_fbconfig, attrib, value);
}

static GLXContext eq_glXCreateContext(Display *dpy, XVisualInfo *vis, GLXContext shareList, Bool direct) {
    (void)dpy; (void)vis; (void)direct;
    eq_glx_ctx_t *share = (eq_glx_ctx_t *)shareList;
    eq_glx_ctx_t *ctx = calloc(1, sizeof(eq_glx_ctx_t));
    if (!ctx) return NULL;
    ctx->osmesa = OSMesaCreateContextExt(OSMESA_BGRA, 24, 8, 0, share ? share->osmesa : NULL);
    if (!ctx->osmesa) { free(ctx); return NULL; }
    return (GLXContext)ctx;
}

static GLXContext eq_glXCreateNewContext(Display *dpy, GLXFBConfig config, int render_type, GLXContext share_list, Bool direct) {
    (void)config; (void)render_type;
    return eq_glXCreateContext(dpy, NULL, share_list, direct);
}

static void eq_glXDestroyContext(Display *dpy, GLXContext glx_ctx) {
    (void)dpy;
    eq_glx_ctx_t *ctx = (eq_glx_ctx_t *)glx_ctx;
    if (!ctx) return;
    if (g_cur_ctx == ctx) g_cur_ctx = NULL;
    if (ctx->ximg) { ctx->ximg->data = NULL; XDestroyImage(ctx->ximg); }
    if (ctx->gc && ctx->dpy) XFreeGC(ctx->dpy, ctx->gc);
    free(ctx->fb);
    if (ctx->osmesa) OSMesaDestroyContext(ctx->osmesa);
    free(ctx);
}

static Bool eq_ensure_surface(eq_glx_ctx_t *ctx, Display *dpy, GLXDrawable draw) {
    Window root;
    int x = 0, y = 0;
    unsigned int w = 854, h = 480, bw = 0, depth = 24;
    if (!XGetGeometry(dpy, (Drawable)draw, &root, &x, &y, &w, &h, &bw, &depth)) {
        w = 854; h = 480;
    }
    if (w == 0) w = 854;
    if (h == 0) h = 480;

    if (!ctx->fb || ctx->width != (int)w || ctx->height != (int)h) {
        free(ctx->fb);
        ctx->fb = malloc((size_t)w * (size_t)h * 4);
        if (!ctx->fb) return False;
        ctx->width = (int)w;
        ctx->height = (int)h;
        if (ctx->ximg) { ctx->ximg->data = NULL; XDestroyImage(ctx->ximg); ctx->ximg = NULL; }
        Visual *vis = DefaultVisual(dpy, DefaultScreen(dpy));
        ctx->ximg = XCreateImage(dpy, vis, 24, ZPixmap, 0, (char *)ctx->fb, w, h, 32, (int)w * 4);
    }
    if (!ctx->gc) {
        ctx->gc = XCreateGC(dpy, (Drawable)draw, 0, NULL);
    }
    ctx->dpy = dpy;
    ctx->drawable = draw;
    return True;
}

static Bool eq_glXMakeCurrent(Display *dpy, GLXDrawable drawable, GLXContext glx_ctx) {
    if (!glx_ctx || !drawable) {
        OSMesaMakeCurrent(NULL, NULL, GL_UNSIGNED_BYTE, 0, 0);
        g_cur_ctx = NULL;
        return True;
    }
    eq_glx_ctx_t *ctx = (eq_glx_ctx_t *)glx_ctx;
    if (!eq_ensure_surface(ctx, dpy, drawable)) return False;
    if (!OSMesaMakeCurrent(ctx->osmesa, ctx->fb, GL_UNSIGNED_BYTE, ctx->width, ctx->height)) {
        return False;
    }
    OSMesaPixelStore(OSMESA_Y_UP, 0);
    g_cur_ctx = ctx;
    return True;
}

static Bool eq_glXMakeContextCurrent(Display *dpy, GLXDrawable draw, GLXDrawable read, GLXContext ctx) {
    (void)read;
    return eq_glXMakeCurrent(dpy, draw, ctx);
}

static void eq_glXSwapBuffers(Display *dpy, GLXDrawable drawable) {
    eq_glx_ctx_t *ctx = g_cur_ctx;
    if (!ctx || !ctx->fb) return;
    eq_ensure_surface(ctx, dpy, drawable);
    if (!ctx->ximg) return;
    glFinish();
    XPutImage(dpy, (Drawable)drawable, ctx->gc, ctx->ximg, 0, 0, 0, 0,
              (unsigned int)ctx->width, (unsigned int)ctx->height);
    XFlush(dpy);
}

static GLXContext eq_glXGetCurrentContext(void) { return (GLXContext)g_cur_ctx; }
static GLXDrawable eq_glXGetCurrentDrawable(void) { return g_cur_ctx ? g_cur_ctx->drawable : None; }
static Display *eq_glXGetCurrentDisplay(void) { return g_cur_ctx ? g_cur_ctx->dpy : NULL; }
static Bool eq_glXIsDirect(Display *dpy, GLXContext ctx) { (void)dpy; (void)ctx; return True; }
static void eq_glXWaitGL(void) { glFinish(); }
static void eq_glXWaitX(void) {}
static GLXWindow eq_glXCreateWindow(Display *dpy, GLXFBConfig config, Window win, const int *attrib_list) {
    (void)dpy; (void)config; (void)attrib_list; return (GLXWindow)win;
}
static void eq_glXDestroyWindow(Display *dpy, GLXWindow win) { (void)dpy; (void)win; }

bool extgl_Open(JNIEnv *env) {
    (void)env;
    lwjgl_glXQueryExtension = eq_glXQueryExtension;
    lwjgl_glXQueryVersion = eq_glXQueryVersion;
    lwjgl_glXQueryExtensionsString = eq_glXQueryExtensionsString;
    lwjgl_glXGetClientString = eq_glXGetClientString;
    lwjgl_glXQueryServerString = eq_glXQueryServerString;
    lwjgl_glXChooseVisual = eq_glXChooseVisual;
    lwjgl_glXChooseFBConfig = eq_glXChooseFBConfig;
    lwjgl_glXGetFBConfigs = eq_glXGetFBConfigs;
    lwjgl_glXGetFBConfigAttrib = eq_glXGetFBConfigAttrib;
    lwjgl_glXGetVisualFromFBConfig = eq_glXGetVisualFromFBConfig;
    lwjgl_glXGetConfig = eq_glXGetConfig;
    lwjgl_glXCreateContext = eq_glXCreateContext;
    lwjgl_glXCreateNewContext = eq_glXCreateNewContext;
    lwjgl_glXDestroyContext = eq_glXDestroyContext;
    lwjgl_glXMakeCurrent = eq_glXMakeCurrent;
    lwjgl_glXMakeContextCurrent = eq_glXMakeContextCurrent;
    lwjgl_glXSwapBuffers = eq_glXSwapBuffers;
    lwjgl_glXGetCurrentContext = eq_glXGetCurrentContext;
    lwjgl_glXGetCurrentDrawable = eq_glXGetCurrentDrawable;
    lwjgl_glXGetCurrentReadDrawable = eq_glXGetCurrentDrawable;
    lwjgl_glXGetCurrentDisplay = eq_glXGetCurrentDisplay;
    lwjgl_glXIsDirect = eq_glXIsDirect;
    lwjgl_glXWaitGL = eq_glXWaitGL;
    lwjgl_glXWaitX = eq_glXWaitX;
    lwjgl_glXCreateWindow = eq_glXCreateWindow;
    lwjgl_glXDestroyWindow = eq_glXDestroyWindow;
    return true;
}

extern void *eq_gl_lookup(const char *name);

void *extgl_GetProcAddress(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "glXQueryVersion") == 0) return (void *)eq_glXQueryVersion;
    if (strcmp(name, "glXSwapBuffers") == 0) return (void *)eq_glXSwapBuffers;
    if (strcmp(name, "glXMakeCurrent") == 0) return (void *)eq_glXMakeCurrent;
    void *p = (void *)OSMesaGetProcAddress(name);
    if (!p) p = eq_gl_lookup(name);
    return p;
}

void extgl_Close(void) {}

bool extgl_InitGLX(Display *disp, int screen, GLXExtensions *extension_flags) {
    (void)disp; (void)screen;
    memset(extension_flags, 0, sizeof(*extension_flags));
    extension_flags->GLX12 = true;
    extension_flags->GLX13 = true;
    extension_flags->GLX14 = true;
    return true;
}

/* ---------- OpenAL static lookup ---------- */
extern void *eq_openal_lookup(const char *name);
static int g_oal_loaded = 0;

void *extal_NativeGetFunctionPointer(const char *function) {
    return eq_openal_lookup(function);
}

void extal_LoadLibrary(JNIEnv *env, jstring path) {
    (void)env; (void)path;
    g_oal_loaded = 1;
}

void extal_UnloadLibrary(void) {
    g_oal_loaded = 0;
}

/* ---------- Minimal X11 extension stubs (Xxf86vm with virtual mode, Xrandr, Xcursor) ---------- */
Bool XF86VidModeQueryExtension(Display *dpy, int *ev, int *err) {
    (void)dpy;
    if (ev) *ev = 0;
    if (err) *err = 0;
    return True;
}
Bool XF86VidModeQueryVersion(Display *dpy, int *maj, int *min) {
    (void)dpy;
    if (maj) *maj = 2;
    if (min) *min = 2;
    return True;
}
Bool XF86VidModeGetAllModeLines(Display *dpy, int scr, int *n, XF86VidModeModeInfo ***modes) {
    int w = DisplayWidth(dpy, scr);
    int h = DisplayHeight(dpy, scr);
    if (w <= 0) w = 1600;
    if (h <= 0) h = 900;
    XF86VidModeModeInfo **arr = calloc(1, sizeof(XF86VidModeModeInfo *));
    XF86VidModeModeInfo *m = calloc(1, sizeof(XF86VidModeModeInfo));
    if (!arr || !m) { free(arr); free(m); return False; }
    m->hdisplay = (unsigned short)w;
    m->htotal   = (unsigned short)w;
    m->vdisplay = (unsigned short)h;
    m->vtotal   = (unsigned short)h;
    m->dotclock = (unsigned int)((uint64_t)w * (uint64_t)h * 60ULL / 1000ULL);
    arr[0] = m;
    if (n) *n = 1;
    if (modes) *modes = arr;
    return True;
}
Bool XF86VidModeSwitchToMode(Display *dpy, int scr, XF86VidModeModeInfo *mode) {
    (void)dpy; (void)scr; (void)mode; return True;
}
Bool XF86VidModeSetViewPort(Display *dpy, int scr, int x, int y) {
    (void)dpy; (void)scr; (void)x; (void)y; return True;
}
Bool XF86VidModeGetGammaRampSize(Display *dpy, int scr, int *size) {
    (void)dpy; (void)scr;
    if (size) *size = 256;
    return True;
}
Bool XF86VidModeGetGammaRamp(Display *dpy, int scr, int size, unsigned short *r, unsigned short *g, unsigned short *b) {
    (void)dpy; (void)scr;
    for (int i = 0; i < size; i++) {
        unsigned short v = (unsigned short)((i * 65535) / (size > 1 ? size - 1 : 1));
        if (r) r[i] = v;
        if (g) g[i] = v;
        if (b) b[i] = v;
    }
    return True;
}
Bool XF86VidModeSetGammaRamp(Display *dpy, int scr, int size, unsigned short *r, unsigned short *g, unsigned short *b) {
    (void)dpy; (void)scr; (void)size; (void)r; (void)g; (void)b; return True;
}

Bool XRRQueryExtension(Display *dpy, int *ev, int *err) {
    (void)dpy; (void)ev; (void)err; return False;
}
Bool XRRQueryVersion(Display *dpy, int *maj, int *min) {
    (void)dpy; (void)maj; (void)min; return False;
}
void *XRRGetScreenInfo(Display *dpy, Window w) { (void)dpy; (void)w; return NULL; }
void XRRFreeScreenConfigInfo(void *c) { (void)c; }
void *XRRSizes(void *c, int *n) { (void)c; if (n) *n = 0; return NULL; }
int XRRSetScreenConfig(Display *dpy, void *c, Drawable d, int idx, unsigned short rot, Time t) {
    (void)dpy; (void)c; (void)d; (void)idx; (void)rot; (void)t; return 0;
}
int XRRSetScreenConfigAndRate(Display *dpy, void *c, Drawable d, int idx, unsigned short rot, short rate, Time t) {
    (void)dpy; (void)c; (void)d; (void)idx; (void)rot; (void)rate; (void)t; return 0;
}
short *XRRRates(void *c, int size_index, int *nrates) { (void)c; (void)size_index; if (nrates) *nrates = 0; return NULL; }
int XRRConfigCurrentConfiguration(void *c, unsigned short *rot) { (void)c; (void)rot; return 0; }
short XRRConfigCurrentRate(void *c) { (void)c; return 60; }

Bool XcursorSupportsARGB(Display *dpy) { (void)dpy; return False; }
Bool XcursorSupportsAnim(Display *dpy) { (void)dpy; return False; }
void *XcursorImageCreate(int w, int h) { (void)w; (void)h; return NULL; }
void XcursorImageDestroy(void *img) { (void)img; }
Cursor XcursorImageLoadCursor(Display *dpy, void *img) { (void)dpy; (void)img; return None; }
void *XcursorImagesCreate(int size) { (void)size; return NULL; }
void XcursorImagesDestroy(void *imgs) { (void)imgs; }
Cursor XcursorImagesLoadCursor(Display *dpy, void *imgs) { (void)dpy; (void)imgs; return None; }

void *XRRConfigSizes(void *c, int *n) { (void)c; if (n) *n = 0; return NULL; }
Time XRRConfigTimes(void *c, Time *t) { (void)c; (void)t; return 0; }
int JAWT_GetAWT(void *env, void *awt) { (void)env; (void)awt; return 0; }
void *extcl_NativeGetFunctionPointer(const char *f) { (void)f; return NULL; }
