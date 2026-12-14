/*
 * glfbo_probe — live OpenGL-offscreen compatibility probe for the 780M.
 *
 * On this stack Apple's OpenGL is layered over Metal (GL renderer reports
 * "NVMTL over RADV"), which is also the path ANGLE/Safari WebGL takes
 * (ANGLE -> Metal -> NVMTL -> RADV). This probe exercises that path without a
 * window:
 *
 *   1. a compiled vertex/fragment program sampling a texture,
 *   2. a full-screen triangle pair with a depth test (nearer draw must win,
 *      a later farther draw must be rejected),
 *   3. a 4x multisampled FBO resolved with glBlitFramebuffer and read back,
 *   4. glReadPixels of colour and depth,
 *   5. an GL_SRGB8_ALPHA8 render target to check the sRGB encode path.
 *
 * It only reads/writes its own offscreen objects; it never installs or
 * replaces a driver. Exit code 0 means every hard check passed.
 */
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(const char *what, int ok, const char *detail)
{
    printf("%-34s %s%s%s\n", what, ok ? "ok" : "WRONG", detail && *detail ? "  " : "", detail ? detail : "");
    failures += !ok;
}

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "shader compile failed:\n%s\n", log);
        exit(2);
    }
    return s;
}

static GLuint program(void)
{
    static const char *vs =
        "#version 150 core\n"
        "in vec2 a_pos;\n"
        "uniform float u_z;\n"
        "void main() { gl_Position = vec4(a_pos, u_z, 1.0); }\n";
    static const char *fs =
        "#version 150 core\n"
        "uniform sampler2D u_tex;\n"
        "uniform vec4 u_color;\n"
        "out vec4 o;\n"
        "void main() { o = u_color * texture(u_tex, vec2(0.5)); }\n";
    GLuint p = glCreateProgram();
    glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
    glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
    glBindAttribLocation(p, 0, "a_pos");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = "";
        glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "program link failed:\n%s\n", log);
        exit(2);
    }
    return p;
}

static GLuint fullscreen_vao(void)
{
    static const float verts[] = {
        -1, -1, 1, -1, -1, 1,
        -1, 1, 1, -1, 1, 1,
    };
    GLuint vao, vbo;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);
    return vao;
}

static GLuint white_texture(void)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    const unsigned char white[4] = {255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

static void make_targets(GLuint *fbo, GLuint *color, GLuint *depth, int samples, GLenum color_fmt, int w, int h)
{
    glGenFramebuffers(1, fbo);
    glGenRenderbuffers(1, color);
    glGenRenderbuffers(1, depth);
    glBindRenderbuffer(GL_RENDERBUFFER, *color);
    if (samples > 0)
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, color_fmt, w, h);
    else
        glRenderbufferStorage(GL_RENDERBUFFER, color_fmt, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER, *depth);
    if (samples > 0)
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH_COMPONENT24, w, h);
    else
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, *color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, *depth);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "framebuffer incomplete: 0x%x (samples %d)\n", st, samples);
        exit(2);
    }
}

static void draw_scene(GLuint prog, GLuint vao, GLuint tex, int w, int h)
{
    glViewport(0, 0, w, h);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glBindVertexArray(vao);
    glUseProgram(prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(glGetUniformLocation(prog, "u_tex"), 0);
    /* Back green at z=0.5, near blue at z=0.25, then a farther red draw that
     * must be depth-rejected. */
    const struct { float z, r, g, b; } draws[] = {
        {0.50f, 0, 1, 0},
        {0.25f, 0, 0, 1},
        {0.90f, 1, 0, 0},
    };
    for (unsigned i = 0; i < sizeof draws / sizeof draws[0]; i++) {
        glUniform1f(glGetUniformLocation(prog, "u_z"), draws[i].z);
        glUniform4f(glGetUniformLocation(prog, "u_color"), draws[i].r, draws[i].g, draws[i].b, 1);
        glDrawArrays(GL_TRIANGLES, 0, 6);
    }
    glFinish();
}

static void read_center(GLuint fbo, int w, int h, unsigned char out[4], float *depth)
{
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
    if (depth)
        glReadPixels(w / 2, h / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
}

int main(void)
{
    const int W = 64, H = 64;
    CGLPixelFormatAttribute attrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_3_2_Core,
        kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, (CGLPixelFormatAttribute)0,
    };
    CGLPixelFormatObj pf;
    GLint n = 0;
    CGLContextObj ctx;
    if (CGLChoosePixelFormat(attrs, &pf, &n) || !pf || CGLCreateContext(pf, NULL, &ctx)) {
        fprintf(stderr, "no accelerated core-profile GL context\n");
        return 2;
    }
    CGLSetCurrentContext(ctx);
    printf("GL_VENDOR   %s\n", glGetString(GL_VENDOR));
    printf("GL_RENDERER %s\n", glGetString(GL_RENDERER));
    printf("GL_VERSION  %s\n", glGetString(GL_VERSION));

    GLuint prog = program();
    GLuint vao = fullscreen_vao();
    GLuint tex = white_texture();

    /* 1. single-sample offscreen render, texture sample + depth test. */
    GLuint fbo, color, depth;
    make_targets(&fbo, &color, &depth, 0, GL_RGBA8, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    draw_scene(prog, vao, tex, W, H);
    unsigned char px[4] = {0, 0, 0, 0};
    float z = -1.0f;
    read_center(fbo, W, H, px, &z);
    int ok = px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255;
    char buf[160];
    snprintf(buf, sizeof buf, "centre %u %u %u %u (want 0 0 255 255)", px[0], px[1], px[2], px[3]);
    check("FBO triangle + texture + depth", ok, buf);
    GLenum err = glGetError();
    snprintf(buf, sizeof buf, "glGetError 0x%x", err);
    check("no GL error after draw/readback", err == GL_NO_ERROR, buf);
    snprintf(buf, sizeof buf, "depth %.3f (want 0.625)", z);
    check("depth readback", z > 0.62f && z < 0.63f, buf);

    /* 2. MSAA 4x target, rendered then resolved with glBlitFramebuffer. */
    GLuint mfbo, mcolor, mdepth, rfbo, rcolor, rdepth;
    make_targets(&mfbo, &mcolor, &mdepth, 4, GL_RGBA8, W, H);
    make_targets(&rfbo, &rcolor, &rdepth, 0, GL_RGBA8, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, mfbo);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    draw_scene(prog, vao, tex, W, H);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, mfbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, rfbo);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, rfbo);
    read_center(rfbo, W, H, px, NULL);
    ok = px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255;
    snprintf(buf, sizeof buf, "centre %u %u %u %u (want 0 0 255 255)", px[0], px[1], px[2], px[3]);
    check("MSAA 4x render + blit resolve", ok, buf);

    /* 3. sRGB target: linear 0.5 must encode to about 188. */
    GLuint sfbo, scolor, sdepth;
    make_targets(&sfbo, &scolor, &sdepth, 0, GL_SRGB8_ALPHA8, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
    glEnable(GL_FRAMEBUFFER_SRGB);
    glClearColor(0.5f, 0.5f, 0.5f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_FRAMEBUFFER_SRGB);
    read_center(sfbo, W, H, px, NULL);
    ok = px[0] >= 186 && px[0] <= 190 && px[1] == px[0] && px[2] == px[0];
    snprintf(buf, sizeof buf, "centre %u %u %u %u (want ~188)", px[0], px[1], px[2], px[3]);
    check("sRGB8 clear encode", ok, buf);

    /* 4. legacy GL 2.1 context, as older Safari/WebGL fallbacks use. */
    CGLPixelFormatAttribute lattrs[] = {
        kCGLPFAOpenGLProfile, (CGLPixelFormatAttribute)kCGLOGLPVersion_Legacy,
        kCGLPFAAccelerated, kCGLPFAAllowOfflineRenderers, (CGLPixelFormatAttribute)0,
    };
    CGLPixelFormatObj lpf;
    CGLContextObj lctx;
    if (!CGLChoosePixelFormat(lattrs, &lpf, &n) && lpf && !CGLCreateContext(lpf, NULL, &lctx)) {
        CGLSetCurrentContext(lctx);
        printf("legacy GL_RENDERER %s (%s context)\n", glGetString(GL_RENDERER), lctx == ctx ? "SAME" : "distinct");
        GLuint lfbo, lcolor, ldepth;
        make_targets(&lfbo, &lcolor, &ldepth, 0, GL_RGBA8, 8, 8);
        glBindFramebuffer(GL_FRAMEBUFFER, lfbo);
        glViewport(0, 0, 8, 8);
        glClearColor(0.25f, 0.5f, 0.75f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
        glBindFramebuffer(GL_READ_FRAMEBUFFER, lfbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        ok = px[0] > 60 && px[0] < 68 && px[1] > 124 && px[1] < 132 && px[2] > 188 && px[2] < 196;
        snprintf(buf, sizeof buf, "centre %u %u %u %u (want 64 128 191), error 0x%x", px[0], px[1], px[2], px[3], glGetError());
        check("legacy 2.1 context clear + read", ok, buf);
        glDeleteFramebuffers(1, &lfbo);
        glDeleteRenderbuffers(1, &lcolor);
        glDeleteRenderbuffers(1, &ldepth);
        CGLSetCurrentContext(NULL);
        CGLDestroyContext(lctx);
        CGLDestroyPixelFormat(lpf);
    } else {
        check("legacy 2.1 context", 0, "no legacy context");
    }

    glDeleteTextures(1, &tex);
    glDeleteVertexArrays(1, &vao);
    glDeleteProgram(prog);
    glDeleteFramebuffers(1, &fbo);
    glDeleteRenderbuffers(1, &color);
    glDeleteRenderbuffers(1, &depth);
    glDeleteFramebuffers(1, &mfbo);
    glDeleteRenderbuffers(1, &mcolor);
    glDeleteRenderbuffers(1, &mdepth);
    glDeleteFramebuffers(1, &rfbo);
    glDeleteRenderbuffers(1, &rcolor);
    glDeleteRenderbuffers(1, &rdepth);
    glDeleteFramebuffers(1, &sfbo);
    glDeleteRenderbuffers(1, &scolor);
    glDeleteRenderbuffers(1, &sdepth);
    CGLSetCurrentContext(NULL);
    CGLDestroyContext(ctx);
    CGLDestroyPixelFormat(pf);
    printf("glfbo_probe: %s\n", failures ? "FAIL" : "OK");
    return failures ? 1 : 0;
}