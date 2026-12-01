/*
 * Static OSMesa + X11 shaded 3D cube test for EquantOS.
 * Renders via real Mesa OpenGL (OSMesaCreateContext + swrast) into an RGBA
 * buffer and blits strips to Xfbdev over /tmp/.X11-unix/X0.
 */
#include <GL/osmesa.h>
#include <GL/gl.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WIN_W 640
#define WIN_H 480

typedef struct {
    int fd;
    uint32_t rid_base, rid_mask, rid_next;
    uint32_t root;
    uint8_t depth;
} x11_conn_t;

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; return -1; }
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int x11_connect(x11_conn_t *c) {
    memset(c, 0, sizeof(*c));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, "/tmp/.X11-unix/X0");
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect /tmp/.X11-unix/X0"); close(fd); return -1;
    }
    c->fd = fd;
    uint8_t req[12] = {0};
    req[0] = 'l';
    *(uint16_t *)(req + 2) = 11;
    if (write_all(fd, req, sizeof(req)) < 0) return -1;
    uint8_t hdr[8];
    if (read_all(fd, hdr, sizeof(hdr)) < 0) return -1;
    size_t extra = (size_t)(*(uint16_t *)(hdr + 6)) * 4;
    uint8_t *setup = malloc(extra);
    if (!setup || read_all(fd, setup, extra) < 0 || hdr[0] != 1) {
        free(setup); return -1;
    }
    c->rid_base = *(uint32_t *)(setup + 4);
    c->rid_mask = *(uint32_t *)(setup + 8);
    uint16_t vlen = *(uint16_t *)(setup + 16);
    uint8_t nf = setup[21];
    size_t off = 32 + ((vlen + 3) & ~3u) + (size_t)nf * 8;
    c->root = *(uint32_t *)(setup + off);
    c->depth = setup[off + 38];
    free(setup);
    return 0;
}

static uint32_t x11_id(x11_conn_t *c) {
    return c->rid_base | ((c->rid_next++) & c->rid_mask);
}

static void x11_create_map_gc(x11_conn_t *c, uint32_t wid, uint32_t gcid) {
    uint32_t cw[9] = {0};
    cw[0] = 1u | (9u << 16);
    cw[1] = wid; cw[2] = c->root;
    cw[3] = 80u | (80u << 16);
    cw[4] = WIN_W | (WIN_H << 16);
    cw[5] = (1u << 16);
    cw[7] = (1u << 1); cw[8] = 0x00101018;
    write_all(c->fd, cw, sizeof(cw));

    uint32_t gc[4] = { 55u | (4u << 16), gcid, wid, 0 };
    write_all(c->fd, gc, sizeof(gc));

    uint32_t mp[2] = { 8u | (2u << 16), wid };
    write_all(c->fd, mp, sizeof(mp));
}

static void x11_blit_strip(x11_conn_t *c, uint32_t wid, uint32_t gcid,
                           const uint32_t *px, int y, int h) {
    uint32_t bytes = (uint32_t)WIN_W * (uint32_t)h * 4u;
    uint32_t hdr[6] = {
        72u | (2u << 8) | ((6u + bytes / 4u) << 16),
        wid, gcid, WIN_W | ((uint32_t)h << 16),
        (uint32_t)y << 16, ((uint32_t)c->depth << 8)
    };
    write_all(c->fd, hdr, sizeof(hdr));
    write_all(c->fd, px + (size_t)y * WIN_W, bytes);
}

static void draw_gl_cube(float angle) {
    glClearColor(0.10f, 0.14f, 0.22f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glTranslatef(0.0f, 0.0f, -3.5f);
    glRotatef(angle, 1.0f, 0.7f, 0.3f);

    glBegin(GL_QUADS);
    // Front (grass green)
    glColor3f(0.30f, 0.78f, 0.30f);
    glVertex3f(-1,-1, 1); glVertex3f( 1,-1, 1); glVertex3f( 1, 1, 1); glVertex3f(-1, 1, 1);
    // Back (dirt brown)
    glColor3f(0.55f, 0.36f, 0.22f);
    glVertex3f(-1,-1,-1); glVertex3f(-1, 1,-1); glVertex3f( 1, 1,-1); glVertex3f( 1,-1,-1);
    // Top (sky blue)
    glColor3f(0.35f, 0.70f, 0.95f);
    glVertex3f(-1, 1,-1); glVertex3f(-1, 1, 1); glVertex3f( 1, 1, 1); glVertex3f( 1, 1,-1);
    // Bottom (stone gray)
    glColor3f(0.45f, 0.45f, 0.48f);
    glVertex3f(-1,-1,-1); glVertex3f( 1,-1,-1); glVertex3f( 1,-1, 1); glVertex3f(-1,-1, 1);
    // Right (gold)
    glColor3f(0.95f, 0.75f, 0.20f);
    glVertex3f( 1,-1,-1); glVertex3f( 1, 1,-1); glVertex3f( 1, 1, 1); glVertex3f( 1,-1, 1);
    // Left (redstone)
    glColor3f(0.85f, 0.22f, 0.22f);
    glVertex3f(-1,-1,-1); glVertex3f(-1,-1, 1); glVertex3f(-1, 1, 1); glVertex3f(-1, 1,-1);
    glEnd();
    glFinish();
}

int main(void) {
    x11_conn_t c;
    if (x11_connect(&c) < 0) return 1;
    uint32_t wid = x11_id(&c), gcid = x11_id(&c);
    x11_create_map_gc(&c, wid, gcid);

    OSMesaContext ctx = OSMesaCreateContextExt(OSMESA_BGRA, 24, 0, 0, NULL);
    if (!ctx) { fprintf(stderr, "OSMesaCreateContextExt failed\n"); return 1; }

    uint32_t *fb = malloc((size_t)WIN_W * WIN_H * 4);
    if (!fb) return 1;
    if (!OSMesaMakeCurrent(ctx, fb, GL_UNSIGNED_BYTE, WIN_W, WIN_H)) {
        fprintf(stderr, "OSMesaMakeCurrent failed\n"); return 1;
    }
    OSMesaPixelStore(OSMESA_Y_UP, 0);

    printf("osmesa_cube: GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",
           glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));

    glViewport(0, 0, WIN_W, WIN_H);
    glEnable(GL_DEPTH_TEST);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    float aspect = (float)WIN_W / (float)WIN_H;
    float fH = tanf(45.0f / 360.0f * 3.14159265f) * 0.1f;
    float fW = fH * aspect;
    glFrustum(-fW, fW, -fH, fH, 0.1f, 100.0f);

    for (int frame = 0; frame < 180; frame++) {
        draw_gl_cube((float)frame * 2.0f);
        for (int y = 0; y < WIN_H; y += 60) {
            x11_blit_strip(&c, wid, gcid, fb, y, 60);
        }
        struct timespec ts = {0, 16000000L};
        nanosleep(&ts, NULL);
    }

    OSMesaDestroyContext(ctx);
    free(fb);
    close(c.fd);
    return 0;
}
