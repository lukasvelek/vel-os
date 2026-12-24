// gears: turning gear wheels drawn with OpenGL ES 2 in an SDL window, and make test-gpu's check of the whole way (SDL, EGL, Mesa,
// /dev/gpu). usage: gears [--test SECONDS]: with it, first draws known colours and a texture and reads them back, then prints the
// renderer, the frames per second and "gears: ok".
#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <GLES2/gl2.h>

// every GL function through SDL, as games do: the program runs without the mesa port too, and says that it is missing
#define FUNCTIONS(F) F(void, glClearColor, (GLfloat, GLfloat, GLfloat, GLfloat)) F(void, glClear, (GLbitfield)) F(void, glEnable, (GLenum)) \
    F(void, glViewport, (GLint, GLint, GLsizei, GLsizei)) F(GLuint, glCreateShader, (GLenum)) \
    F(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *)) F(void, glCompileShader, (GLuint)) \
    F(void, glGetShaderiv, (GLuint, GLenum, GLint *)) F(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    F(GLuint, glCreateProgram, (void)) F(void, glAttachShader, (GLuint, GLuint)) F(void, glBindAttribLocation, (GLuint, GLuint, const GLchar *)) \
    F(void, glLinkProgram, (GLuint)) F(void, glGetProgramiv, (GLuint, GLenum, GLint *)) F(void, glUseProgram, (GLuint)) \
    F(GLint, glGetUniformLocation, (GLuint, const GLchar *)) F(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *)) \
    F(void, glUniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat)) F(void, glGenBuffers, (GLsizei, GLuint *)) \
    F(void, glBindBuffer, (GLenum, GLuint)) F(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    F(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) F(void, glEnableVertexAttribArray, (GLuint)) \
    F(void, glDrawArrays, (GLenum, GLint, GLsizei)) F(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *)) \
    F(const GLubyte *, glGetString, (GLenum)) F(GLenum, glGetError, (void)) F(void, glGenTextures, (GLsizei, GLuint *)) \
    F(void, glBindTexture, (GLenum, GLuint)) F(void, glTexParameteri, (GLenum, GLenum, GLint)) \
    F(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))
#define DECLARE(ret, name, args) static ret (*p_##name) args;
FUNCTIONS(DECLARE)

static int fail(const char *what, const char *why)
{
    printf("gears: %s: %s\n", what, why);
    return 1;
}

static GLuint program(const char *vs, const char *fs)
{
    GLuint p = p_glCreateProgram();
    const char *src[2] = { vs, fs };
    for (int i = 0; i < 2; i++) {
        GLuint s = p_glCreateShader(i == 0 ? GL_VERTEX_SHADER : GL_FRAGMENT_SHADER);
        GLint good;
        char log[500] = "";
        p_glShaderSource(s, 1, &src[i], NULL);
        p_glCompileShader(s);
        p_glGetShaderiv(s, GL_COMPILE_STATUS, &good);
        if (!good) {
            p_glGetShaderInfoLog(s, sizeof(log), NULL, log);
            exit(fail("a shader", log));
        }
        p_glAttachShader(p, s);
    }
    p_glBindAttribLocation(p, 0, "at");
    p_glBindAttribLocation(p, 1, "normal");
    p_glLinkProgram(p);
    GLint good;
    p_glGetProgramiv(p, GL_LINK_STATUS, &good);
    if (!good)
        exit(fail("the shaders", "they don't link"));
    return p;
}

typedef float mat[16]; // by columns
static void mul(mat out, const mat a, const mat b)
{
    mat r;
    for (int i = 0; i < 16; i++)
        r[i] = a[i % 4] * b[i / 4 * 4] + a[i % 4 + 4] * b[i / 4 * 4 + 1] + a[i % 4 + 8] * b[i / 4 * 4 + 2] + a[i % 4 + 12] * b[i / 4 * 4 + 3];
    memcpy(out, r, sizeof(mat));
}
static void turn(mat m, int axis, float angle)
{
    float s = sinf(angle), c = cosf(angle);
    int a = (axis + 1) % 3, b = (axis + 2) % 3;
    mat r = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    r[a * 5] = r[b * 5] = c;
    r[a * 4 + b] = s;
    r[b * 4 + a] = -s;
    mul(m, m, r);
}
static void move(mat m, float x, float y, float z)
{
    mat t = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, y, z, 1 };
    mul(m, m, t);
}

struct gear { GLuint buffer; int count; float x, y, rgb[3], speed, phase; };
static float *v;
static int nv;
static void quad(const float p[4][3]) // two triangles with their normal
{
    float a[3], b[3], n[3];
    for (int i = 0; i < 3; i++)
        a[i] = p[1][i] - p[0][i], b[i] = p[2][i] - p[0][i];
    n[0] = a[1] * b[2] - a[2] * b[1], n[1] = a[2] * b[0] - a[0] * b[2], n[2] = a[0] * b[1] - a[1] * b[0];
    float len = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    static const int order[] = { 0, 1, 2, 0, 2, 3 };
    for (int i = 0; i < 6; i++) {
        for (int k = 0; k < 3; k++)
            v[nv * 6 + k] = p[order[i]][k], v[nv * 6 + 3 + k] = n[k] / len;
        nv++;
    }
}
static void make(struct gear *g, float inner, float outer, float depth, int teeth, float width)
{
    v = malloc(sizeof(float) * 6 * 6 * 4 * 4 * teeth);
    nv = 0;
    float half = width / 2;
    for (int i = 0; i < teeth * 4; i++) { // a tooth: rising flank, top, falling flank, gap
        float a = i * (float)M_PI / 2 / teeth, b = (i + 1) * (float)M_PI / 2 / teeth;
        float ra = i % 4 == 1 || i % 4 == 2 ? outer + depth / 2 : outer - depth / 2;
        float rb = i % 4 == 0 || i % 4 == 1 ? outer + depth / 2 : outer - depth / 2;
        float ca = cosf(a), sa = sinf(a), cb = cosf(b), sb = sinf(b);
#define P(r, c, s, z) { (r) * (c), (r) * (s), z }
        quad((const float[4][3]){ P(inner, ca, sa, half), P(ra, ca, sa, half), P(rb, cb, sb, half), P(inner, cb, sb, half) });
        quad((const float[4][3]){ P(inner, cb, sb, -half), P(rb, cb, sb, -half), P(ra, ca, sa, -half), P(inner, ca, sa, -half) });
        quad((const float[4][3]){ P(ra, ca, sa, half), P(ra, ca, sa, -half), P(rb, cb, sb, -half), P(rb, cb, sb, half) });
        quad((const float[4][3]){ P(inner, cb, sb, half), P(inner, cb, sb, -half), P(inner, ca, sa, -half), P(inner, ca, sa, half) });
    }
    p_glGenBuffers(1, &g->buffer);
    p_glBindBuffer(GL_ARRAY_BUFFER, g->buffer);
    p_glBufferData(GL_ARRAY_BUFFER, nv * 24, v, GL_STATIC_DRAW);
    g->count = nv;
    free(v);
}

static int near(const unsigned char *p, int r, int g, int b) { return abs(p[0] - r) < 3 && abs(p[1] - g) < 3 && abs(p[2] - b) < 3; }

// a clear, and a 2x2 texture over the window: each quarter must have its texel's colour
static int check(int w, int h)
{
    unsigned char p[4];
    p_glClearColor(0.2f, 0.4f, 0.6f, 1);
    p_glClear(GL_COLOR_BUFFER_BIT);
    p_glReadPixels(w / 3, h / 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
    if (!near(p, 51, 102, 153))
        return fail("clear", "another colour was read back");

    static const unsigned char texels[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 250, 200, 150, 255 };
    static const float corners[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    GLuint prog = program("attribute vec2 at; varying vec2 uv; void main() { uv = at * 0.5 + 0.5; gl_Position = vec4(at, 0.0, 1.0); }",
                          "precision mediump float; varying vec2 uv; uniform sampler2D image; void main() { gl_FragColor = texture2D(image, uv); }");
    GLuint buffer, texture;
    p_glUseProgram(prog);
    p_glGenBuffers(1, &buffer);
    p_glBindBuffer(GL_ARRAY_BUFFER, buffer);
    p_glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
    p_glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, NULL);
    p_glEnableVertexAttribArray(0);
    p_glGenTextures(1, &texture);
    p_glBindTexture(GL_TEXTURE_2D, texture);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    for (int i = 0; i < 4; i++) {
        p_glReadPixels(w / 4 + i % 2 * w / 2, h / 4 + i / 2 * h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, p);
        if (!near(p, texels[i * 4], texels[i * 4 + 1], texels[i * 4 + 2]))
            return fail("a texture", "another colour was read back");
    }
    return p_glGetError() == GL_NO_ERROR ? 0 : fail("OpenGL", "an error");
}

int main(int argc, char **argv)
{
    int w = 400, h = 400;
    double seconds = argc == 3 && strcmp(argv[1], "--test") == 0 ? atof(argv[2]) : 0;
    if (SDL_Init(SDL_INIT_VIDEO) < 0)
        return fail("SDL_Init", SDL_GetError());
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 16);
    SDL_Window *window = SDL_CreateWindow("Gears", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, w, h, SDL_WINDOW_OPENGL);
    if (!window || !SDL_GL_CreateContext(window))
        return fail("no OpenGL", SDL_GetError());
#define LOAD(ret, name, args) if (!(p_##name = (ret (*) args)SDL_GL_GetProcAddress(#name))) return fail(#name, "missing");
    FUNCTIONS(LOAD)
    printf("gears: %s, %s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));
    fflush(stdout);
    if (seconds > 0 && check(w, h) != 0)
        return 1;

    GLuint prog = program("attribute vec3 at; attribute vec3 normal; uniform mat4 whole, model; uniform vec4 colour; varying vec4 c;"
                          "void main() { vec3 n = mat3(model[0].xyz, model[1].xyz, model[2].xyz) * normal;"
                          "c = vec4(colour.rgb * (0.25 + 0.75 * max(0.0, dot(n, normalize(vec3(1.0, 1.0, 2.0))))), 1.0); gl_Position = whole * vec4(at, 1.0); }",
                          "precision mediump float; varying vec4 c; void main() { gl_FragColor = c; }");
    p_glUseProgram(prog);
    GLint whole = p_glGetUniformLocation(prog, "whole"), model = p_glGetUniformLocation(prog, "model"), colour = p_glGetUniformLocation(prog, "colour");
    struct gear gears[3] = { { .x = -3, .y = -2, .rgb = { 0.8f, 0.1f, 0 }, .speed = 1 }, { .x = 3.1f, .y = -2, .rgb = { 0, 0.8f, 0.2f }, .speed = -2, .phase = -9 },
                             { .x = -3.1f, .y = 4.2f, .rgb = { 0.2f, 0.2f, 1 }, .speed = -2, .phase = -25 } };
    make(&gears[0], 1, 4, 0.7f, 20, 1);
    make(&gears[1], 0.5f, 2, 0.7f, 10, 2);
    make(&gears[2], 1.3f, 2, 0.7f, 10, 0.5f);
    p_glEnable(GL_DEPTH_TEST);
    p_glEnable(GL_CULL_FACE);
    p_glClearColor(0.08f, 0.09f, 0.11f, 1);
    p_glViewport(0, 0, w, h);

    Uint32 start = SDL_GetTicks(), last = start;
    long frames = 0, since = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e))
            if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)) {
                SDL_Quit();
                return 0;
            }
        Uint32 now = SDL_GetTicks();
        float angle = (now - start) * 0.0012f;
        const float near_z = 5, far_z = 60;
        mat view = { near_z, 0, 0, 0, 0, near_z, 0, 0, 0, 0, -(far_z + near_z) / (far_z - near_z), -1, 0, 0, -2 * far_z * near_z / (far_z - near_z), 0 };
        p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        for (int i = 0; i < 3; i++) {
            struct gear *g = &gears[i];
            mat m = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -40, 1 }, all;
            turn(m, 0, 0.35f);
            turn(m, 1, 0.5f);
            move(m, g->x, g->y, 0);
            turn(m, 2, angle * g->speed + g->phase * (float)M_PI / 180);
            mul(all, view, m);
            p_glUniformMatrix4fv(whole, 1, GL_FALSE, all);
            p_glUniformMatrix4fv(model, 1, GL_FALSE, m);
            p_glUniform4f(colour, g->rgb[0], g->rgb[1], g->rgb[2], 1);
            p_glBindBuffer(GL_ARRAY_BUFFER, g->buffer);
            p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, NULL);
            p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, (void *)12);
            p_glEnableVertexAttribArray(0);
            p_glEnableVertexAttribArray(1);
            p_glDrawArrays(GL_TRIANGLES, 0, g->count);
        }
        SDL_GL_SwapWindow(window);
        frames++, since++;
        if (seconds > 0 && now - start >= seconds * 1000) {
            printf("gears: %.1f frames a second\ngears: ok\n", frames * 1000.0 / (now - start));
            return 0;
        }
        if (seconds == 0 && now - last >= 5000) {
            printf("gears: %.1f frames a second\n", since * 1000.0 / (now - last));
            fflush(stdout);
            last = now, since = 0;
        }
    }
}
