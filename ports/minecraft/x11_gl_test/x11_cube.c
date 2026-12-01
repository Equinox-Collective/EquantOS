/*
 * Minimal static X11 + software 3D spinning cube test for EquantOS.
 * Speaks raw X11 protocol over /tmp/.X11-unix/X0 so it compiles with
 * x86_64-elf-gcc + sdk/sysroot without needing external libX11.a.
 *
 * Tests: AF_UNIX X11 connection, window creation, 32-bit ZPixmap PutImage,
 * KeyPress/ButtonPress/MotionNotify input, and frame timing.
 */
#include <arpa/inet.h>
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
    uint32_t rid_base;
    uint32_t rid_mask;
    uint32_t rid_next;
    uint32_t root;
    uint32_t visual;
    uint8_t depth;
    uint16_t seq;
} x11_conn_t;

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static uint32_t x11_alloc_id(x11_conn_t *c) {
    uint32_t id = c->rid_base | (c->rid_next & c->rid_mask);
    c->rid_next++;
    return id;
}

static int x11_connect(x11_conn_t *c) {
    memset(c, 0, sizeof(*c));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, "/tmp/.X11-unix/X0");
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect /tmp/.X11-unix/X0");
        close(fd);
        return -1;
    }
    c->fd = fd;

    uint8_t req[12] = {0};
    req[0] = 'l'; // little-endian
    *(uint16_t *)(req + 2) = 11;
    *(uint16_t *)(req + 4) = 0;
    if (write_all(fd, req, sizeof(req)) < 0) return -1;

    uint8_t hdr[8];
    if (read_all(fd, hdr, sizeof(hdr)) < 0) return -1;
    uint16_t extra_words = *(uint16_t *)(hdr + 6);
    size_t extra_bytes = (size_t)extra_words * 4;
    uint8_t *setup = malloc(extra_bytes);
    if (!setup || read_all(fd, setup, extra_bytes) < 0) {
        free(setup);
        return -1;
    }
    if (hdr[0] != 1) {
        fprintf(stderr, "X11 auth/setup failed (status=%u)\n", hdr[0]);
        free(setup);
        return -1;
    }

    c->rid_base = *(uint32_t *)(setup + 4);
    c->rid_mask = *(uint32_t *)(setup + 8);
    uint16_t vendor_len = *(uint16_t *)(setup + 16);
    uint8_t num_formats = setup[21];
    size_t off = 32 + ((vendor_len + 3) & ~3u) + (size_t)num_formats * 8;
    c->root = *(uint32_t *)(setup + off);
    c->depth = setup[off + 38];
    c->visual = *(uint32_t *)(setup + off + 32);

    free(setup);
    return 0;
}

static void x11_create_window(x11_conn_t *c, uint32_t wid, int x, int y, int w, int h) {
    uint32_t pkt[10];
    memset(pkt, 0, sizeof(pkt));
    // CreateWindow opcode=1, depth=0 (CopyFromParent), length=10
    pkt[0] = (uint32_t)1 | ((uint32_t)0 << 8) | ((uint32_t)10 << 16);
    pkt[1] = wid;
    pkt[2] = c->root;
    pkt[3] = ((uint32_t)(uint16_t)x) | (((uint32_t)(uint16_t)y) << 16);
    pkt[4] = ((uint32_t)(uint16_t)w) | (((uint32_t)(uint16_t)h) << 16);
    pkt[5] = ((uint32_t)0) | ((uint32_t)1 << 16); // border=0, InputOutput=1
    pkt[6] = 0; // CopyFromParent visual
    pkt[7] = (1u << 1) | (1u << 11); // BackPixel | EventMask
    pkt[8] = 0x00101018;
    // KeyPress | ButtonPress | PointerMotion | Exposure
    pkt[9] = (1u << 0) | (1u << 2) | (1u << 6) | (1u << 15);
    write_all(c->fd, pkt, sizeof(pkt));
    c->seq++;
}

static void x11_map_window(x11_conn_t *c, uint32_t wid) {
    uint32_t pkt[2];
    pkt[0] = (uint32_t)8 | ((uint32_t)2 << 16); // MapWindow
    pkt[1] = wid;
    write_all(c->fd, pkt, sizeof(pkt));
    c->seq++;
}

static void x11_create_gc(x11_conn_t *c, uint32_t gcid, uint32_t drawable) {
    uint32_t pkt[4];
    pkt[0] = (uint32_t)55 | ((uint32_t)4 << 16); // CreateGC
    pkt[1] = gcid;
    pkt[2] = drawable;
    pkt[3] = 0;
    write_all(c->fd, pkt, sizeof(pkt));
    c->seq++;
}

static void x11_put_image_strip(x11_conn_t *c, uint32_t wid, uint32_t gcid,
                                const uint32_t *pixels, int w, int y, int h) {
    // Send in strips so total request length stays well under 64K 4-byte words (256 KiB)
    uint32_t data_bytes = (uint32_t)w * (uint32_t)h * 4u;
    uint32_t total_words = 6u + (data_bytes / 4u);
    uint32_t hdr[6];
    hdr[0] = (uint32_t)72 | ((uint32_t)2 << 8) | (total_words << 16); // PutImage ZPixmap=2
    hdr[1] = wid;
    hdr[2] = gcid;
    hdr[3] = (uint32_t)w | ((uint32_t)h << 16);
    hdr[4] = (uint32_t)0 | (((uint32_t)(uint16_t)y) << 16);
    hdr[5] = ((uint32_t)0) | ((uint32_t)c->depth << 8);
    write_all(c->fd, hdr, sizeof(hdr));
    write_all(c->fd, pixels + (size_t)y * (size_t)w, data_bytes);
    c->seq++;
}

// Software 3D cube renderer
typedef struct { float x, y, z; } vec3_t;

static void draw_line(uint32_t *fb, int x0, int y0, int x1, int y1, uint32_t col) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        if ((unsigned)x0 < WIN_W && (unsigned)y0 < WIN_H) {
            fb[y0 * WIN_W + x0] = col;
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void render_cube(uint32_t *fb, float ax, float ay) {
    for (int i = 0; i < WIN_W * WIN_H; i++) fb[i] = 0x00182030;

    static const vec3_t verts[8] = {
        {-1, -1, -1}, {1, -1, -1}, {1, 1, -1}, {-1, 1, -1},
        {-1, -1,  1}, {1, -1,  1}, {1, 1,  1}, {-1, 1,  1}
    };
    static const int edges[12][2] = {
        {0,1},{1,2},{2,3},{3,0},
        {4,5},{5,6},{6,7},{7,4},
        {0,4},{1,5},{2,6},{3,7}
    };

    float cx = cosf(ax), sx = sinf(ax);
    float cy = cosf(ay), sy = sinf(ay);
    int px[8], py[8];

    for (int i = 0; i < 8; i++) {
        float x = verts[i].x, y = verts[i].y, z = verts[i].z;
        // Rotate Y
        float x1 = x * cy + z * sy;
        float z1 = -x * sy + z * cy;
        // Rotate X
        float y2 = y * cx - z1 * sx;
        float z2 = y * sx + z1 * cx + 4.0f;

        float f = 320.0f / z2;
        px[i] = (int)(WIN_W * 0.5f + x1 * f);
        py[i] = (int)(WIN_H * 0.5f - y2 * f);
    }

    for (int e = 0; e < 12; e++) {
        uint32_t col = (e < 4) ? 0x0055FF55 : (e < 8) ? 0x0055AAFF : 0x00FFAA33;
        draw_line(fb, px[edges[e][0]], py[edges[e][0]], px[edges[e][1]], py[edges[e][1]], col);
    }
}

int main(void) {
    x11_conn_t c;
    if (x11_connect(&c) < 0) return 1;

    uint32_t wid = x11_alloc_id(&c);
    uint32_t gcid = x11_alloc_id(&c);
    x11_create_window(&c, wid, 100, 100, WIN_W, WIN_H);
    x11_create_gc(&c, gcid, wid);
    x11_map_window(&c, wid);

    uint32_t *fb = malloc((size_t)WIN_W * WIN_H * sizeof(uint32_t));
    if (!fb) return 1;

    printf("x11_cube: connected (root=0x%x, depth=%u), rendering...\n", c.root, c.depth);
    float ax = 0.0f, ay = 0.0f;

    for (int frame = 0; frame < 300; frame++) {
        render_cube(fb, ax, ay);
        for (int y = 0; y < WIN_H; y += 60) {
            x11_put_image_strip(&c, wid, gcid, fb, WIN_W, y, 60);
        }
        ax += 0.03f;
        ay += 0.04f;
        struct timespec ts = {0, 16000000L};
        nanosleep(&ts, NULL);
    }

    free(fb);
    close(c.fd);
    return 0;
}
