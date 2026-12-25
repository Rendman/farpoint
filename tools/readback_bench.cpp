// farpoint-readback-bench: cost of the copy KWin 6.8 makes for a display-only device such as
// farpoint-drm ("CPU import": EglGbmLayerSurface::importWithCpu). Each frame KWin renders on the main
// GPU, then glReadnPixels(GL_BGRA) the whole output into a dumb buffer in system memory, on its
// compositing thread, before the commit.
//
// This reproduces that step on the render node: draw into a WxH RGBA8 framebuffer (so the readback
// has to wait for real rendering), then glReadnPixels into ordinary cached memory (farpoint dumb
// buffers are GEM shmem, also cached). Reports draw+readback and readback-only times.
//
//   farpoint-readback-bench [--render /dev/dri/renderD128] [--size 2560x1440] [--frames 300] [--pace HZ]
// --pace HZ paces the frames like a compositor at that refresh (for use as background load, e.g. two
// instances stand in for KWin compositing and reading back two farpoint outputs).
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

GLuint shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    std::string render = "/dev/dri/renderD128";
    int w = 2560, h = 1440, frames = 300;
    double pace = 0;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--render" && i + 1 < argc) render = argv[++i];
        else if (a == "--size" && i + 1 < argc) std::sscanf(argv[++i], "%dx%d", &w, &h);
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--pace" && i + 1 < argc) pace = std::atof(argv[++i]);
        else { std::fprintf(stderr, "usage: %s [--render PATH] [--size WxH] [--frames N] [--pace HZ]\n", argv[0]); return 2; }
    }
    int fd = open(render.c_str(), O_RDWR | O_CLOEXEC);
    gbm_device* gbm = fd >= 0 ? gbm_create_device(fd) : nullptr;
    if (!gbm) { std::fprintf(stderr, "gbm on %s failed\n", render.c_str()); return 1; }
    auto get_platform_display =
        reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(eglGetProcAddress("eglGetPlatformDisplayEXT"));
    EGLDisplay dpy = get_platform_display(EGL_PLATFORM_GBM_KHR, gbm, nullptr);
    if (!eglInitialize(dpy, nullptr, nullptr)) { std::fprintf(stderr, "eglInitialize failed\n"); return 1; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attr);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        std::fprintf(stderr, "EGL context failed\n");
        return 1;
    }
    if (!std::strstr(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)), "GL_EXT_read_format_bgra"))
        std::fprintf(stderr, "note: no GL_EXT_read_format_bgra\n");

    GLuint tex, fbo;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glViewport(0, 0, w, h);

    // A full-screen pass with per-pixel work, standing in for compositing a desktop frame.
    GLuint prog = glCreateProgram();
    glAttachShader(prog, shader(GL_VERTEX_SHADER,
                                "#version 300 es\nvoid main(){vec2 p=vec2(gl_VertexID&1,gl_VertexID>>1)*4.0-1.0;"
                                "gl_Position=vec4(p,0,1);}"));
    glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
                                "#version 300 es\nprecision highp float;uniform float t;out vec4 c;void main(){"
                                "vec2 u=gl_FragCoord.xy*0.01;c=vec4(fract(sin(u.x+t)*u.y),fract(u.y+t),0.5,1);}"));
    glLinkProgram(prog);
    glUseProgram(prog);
    GLint ut = glGetUniformLocation(prog, "t");

    std::vector<uint8_t> dst(size_t(w) * size_t(h) * 4);
    std::vector<double> total_ms, read_ms;
    const double start = now_ms();
    for (int n = 0; n < frames + 10; ++n) {
        if (pace > 0) {
            double wait = start + n * 1000.0 / pace - now_ms();
            if (wait > 0) usleep(useconds_t(wait * 1000));
        }
        double t0 = now_ms();
        glUniform1f(ut, float(n));
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
        double t1 = now_ms();
        glReadnPixels(0, 0, w, h, GL_BGRA_EXT, GL_UNSIGNED_BYTE, GLsizei(dst.size()), dst.data());
        double t2 = now_ms();
        if (n == 10 || n == 11) {   // sanity: the readback holds this frame's pixels (they change per frame)
            uint64_t sum = 0;
            for (size_t i = 0; i < dst.size(); i += 4097) sum += dst[i];
            if (pace <= 0) std::fprintf(stderr, "frame %d: sample sum %llu, pixel(100,100) BGRA %u %u %u %u\n", n,
                         (unsigned long long)sum, dst[(100 * size_t(w) + 100) * 4], dst[(100 * size_t(w) + 100) * 4 + 1],
                         dst[(100 * size_t(w) + 100) * 4 + 2], dst[(100 * size_t(w) + 100) * 4 + 3]);
        }
        if (n >= 10) {   // warm-up
            total_ms.push_back(t2 - t0);
            read_ms.push_back(t2 - t1);
        }
    }
    std::vector<double> idle_ms;
    for (int n = 0; n < 50; ++n) {
        glFinish();
        double t0 = now_ms();
        glReadnPixels(0, 0, w, h, GL_BGRA_EXT, GL_UNSIGNED_BYTE, GLsizei(dst.size()), dst.data());
        idle_ms.push_back(now_ms() - t0);
    }
    GLenum err = glGetError();
    std::printf("{\"test\":\"kwin_cpu_import_readback\",\"renderer\":\"%s\",\"size\":\"%dx%d\",\"frames\":%d,"
                "\"mbytes\":%.1f,\"draw_plus_readback_ms_p50\":%.2f,\"draw_plus_readback_ms_p95\":%.2f,"
                "\"readback_ms_p50\":%.2f,\"readback_ms_p95\":%.2f,\"readback_finished_frame_ms_p50\":%.2f,"
                "\"gl_error\":%u}\n",
                reinterpret_cast<const char*>(glGetString(GL_RENDERER)), w, h, frames, double(dst.size()) / 1e6,
                pct(total_ms, 0.5), pct(total_ms, 0.95), pct(read_ms, 0.5), pct(read_ms, 0.95), pct(idle_ms, 0.5),
                err);
    return err == GL_NO_ERROR ? 0 : 1;
}
