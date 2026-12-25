// Farpoint bench scene: a deterministic, camera-readable test pattern with
// per-frame timing logs. Used for direct-attached baselines (M0) and, later,
// the matched streamed runs. SDL2 + OpenGL 3.3 core, C++20.
//
// Everything on screen is a function of the frame index, never wall-clock
// time, so a dropped or repeated frame is visible as a jump or a stall:
//
//   * top band     - smooth dark gradient (0..~12% grey): banding / compression
//   * counter row  - frame index as 24 binary cells, plus an 8-cell phase strip
//                    in which exactly one cell (frame % 8) is lit
//   * motion band  - a vertical bar moving --speed px per frame, and a rotating
//                    checkerboard (stand-in for a moving 3D scene)
//   * detail band  - 1-px checkerboard, alternating 1-px red/blue columns and
//                    green/magenta rows (chroma subsampling / text clarity)
//   * flash patch  - bottom-left square, white while a mouse button or the
//                    space bar is held; film it with the input device for
//                    input-to-photon latency
//   * refresh clock - 8 cells right of the flash patch; cell (frame % 8) is
//                    lit, so the camera sees display refreshes in the same shot
//   * --load N     - N iterations of extra fragment math per pixel, so host
//                    render cost can be raised to a game-like level
//   * --fps N      - frames paced to N per second (use with --vsync 0): a game
//                    running below the display's refresh rate
//
// The CSV log has one row per presented frame. Escape or --duration ends it.

#define GL_GLEXT_PROTOTYPES 1
#include <SDL.h>
#include <SDL_opengl.h>
#include <GL/glcorearb.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Options {
    int display = 0;
    bool fullscreen = true;
    int width = 1280, height = 720;  // window mode only
    int vsync = 1;                   // 1 = on, 0 = off, -1 = adaptive
    double duration = 60.0;          // seconds; <= 0 means until Escape
    int load = 0;
    int speed = 8;
    double fps = 0;                  // > 0: frames paced to this rate (a game below the refresh rate)
    std::string out;
    std::string label = "scene";
};

std::int64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

[[noreturn]] void usage(const char* argv0) {
    std::fprintf(stderr,
        "usage: %s [--display N] [--window WxH] [--vsync 0|1|-1] [--duration S]\n"
        "          [--load N] [--speed PX] [--fps N] [--label NAME] [--out FILE.csv]\n", argv0);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if (a == "--display") o.display = std::atoi(next());
        else if (a == "--window") {
            o.fullscreen = false;
            if (std::sscanf(next(), "%dx%d", &o.width, &o.height) != 2) usage(argv[0]);
        }
        else if (a == "--vsync") o.vsync = std::atoi(next());
        else if (a == "--duration") o.duration = std::atof(next());
        else if (a == "--load") o.load = std::atoi(next());
        else if (a == "--speed") o.speed = std::atoi(next());
        else if (a == "--fps") o.fps = std::atof(next());
        else if (a == "--label") o.label = next();
        else if (a == "--out") o.out = next();
        else usage(argv[0]);
    }
    return o;
}

const char* kVertex = R"(#version 330 core
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";

const char* kFragment = R"(#version 330 core
out vec4 color;
uniform int u_frame;
uniform int u_speed;
uniform int u_input;
uniform int u_load;
uniform vec2 u_res;

void main() {
    // Pixel coordinates with y down, integer-aligned.
    ivec2 px = ivec2(gl_FragCoord.x, u_res.y - gl_FragCoord.y);
    float W = u_res.x, H = u_res.y;
    float y = float(px.y) / H;
    vec3 c = vec3(0.08);

    if (y < 0.12) {                                   // dark gradient
        c = vec3(float(px.x) / W * 0.12);
    } else if (y < 0.22) {                            // counter + phase row
        float cell = W / 34.0;
        int idx = int(float(px.x) / cell);
        float inner = mod(float(px.x), cell);
        bool gap = inner < cell * 0.1 || inner > cell * 0.9 || y < 0.135 || y > 0.205;
        if (gap) c = vec3(0.0);
        else if (idx < 24) c = vec3(((u_frame >> (23 - idx)) & 1) == 1 ? 1.0 : 0.15);
        else if (idx >= 26 && idx < 34) c = (idx - 26 == (u_frame & 7)) ? vec3(1.0, 0.9, 0.0) : vec3(0.15, 0.12, 0.0);
        else c = vec3(0.0);
    } else if (y < 0.62) {                            // motion band
        float x = mod(float(u_frame * u_speed), W);
        if (abs(float(px.x) - x) < 16.0) {
            c = vec3(1.0);
        } else {
            float a = float(u_frame) * 0.02;
            vec2 q = vec2(px) - vec2(W * 0.5, H * 0.42);
            q = mat2(cos(a), -sin(a), sin(a), cos(a)) * q;
            ivec2 g = ivec2(floor(q / 48.0));
            c = ((g.x + g.y) & 1) == 0 ? vec3(0.85, 0.35, 0.1) : vec3(0.1, 0.25, 0.7);
        }
    } else if (y < 0.86) {                            // fine detail
        float xf = float(px.x) / W;
        if (xf < 0.25)      c = vec3(((px.x + px.y) & 1) == 0 ? 1.0 : 0.0);
        else if (xf < 0.5)  c = (px.x & 1) == 0 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 0.0, 1.0);
        else if (xf < 0.75) c = (px.y & 1) == 0 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 1.0);
        else                c = ((px.x / 2 + px.y / 2) & 1) == 0 ? vec3(0.9) : vec3(0.1);
    }
    float P = H * 0.12;                               // flash patch side
    if (px.y > int(H) - int(P) && px.x < int(P)) {    // flash patch
        c = u_input != 0 ? vec3(1.0) : vec3(0.0);
    }
    // Refresh clock beside the patch: 8 cells, cell (frame % 8) lit, so a
    // camera filming the patch also sees each display refresh.
    float cx = float(px.x) - P * 1.1;
    if (float(px.y) > H - P * 0.5 && cx >= 0.0 && cx < P * 4.0) {
        int cell = int(cx / (P * 0.5));
        bool edge = mod(cx, P * 0.5) < P * 0.06;
        c = edge ? vec3(0.0) : (cell == (u_frame & 7) ? vec3(1.0, 0.9, 0.0) : vec3(0.12, 0.1, 0.0));
    }
    if (u_load > 0) {                                 // synthetic GPU load
        float acc = 0.0;
        vec2 v = vec2(px) * 0.001 + float(u_frame) * 0.001;
        for (int i = 0; i < u_load; ++i) {
            v = vec2(sin(v.x * 1.7 + v.y), cos(v.y * 1.3 - v.x));
            acc += v.x * v.y;
        }
        c += vec3(acc * 1e-7);
    }
    color = vec4(c, 1.0);
})";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::fprintf(stderr, "shader compile failed:\n%s\n", log);
        std::exit(1);
    }
    return s;
}

std::string json_escape(std::string_view s) {
    std::string r;
    for (char ch : s) {
        if (ch == '"' || ch == '\\') { r += '\\'; r += ch; }
        else if (static_cast<unsigned char>(ch) < 0x20) r += ' ';
        else r += ch;
    }
    return r;
}

struct Row {
    std::int64_t frame, t_ns, cpu_ns, gpu_ns;
    int input;
};

}  // namespace

int main(int argc, char** argv) {
    Options o = parse(argc, argv);

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    int displays = SDL_GetNumVideoDisplays();
    if (o.display < 0 || o.display >= displays) {
        std::fprintf(stderr, "display %d out of range (have %d)\n", o.display, displays);
        return 2;
    }
    SDL_DisplayMode dm{};
    SDL_GetCurrentDisplayMode(o.display, &dm);
    SDL_Rect bounds{};
    SDL_GetDisplayBounds(o.display, &bounds);
    const char* dname = SDL_GetDisplayName(o.display);

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    Uint32 flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN;
    if (o.fullscreen) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_BORDERLESS;
    std::string title = "farpoint-scene " + o.label;
    SDL_Window* win = SDL_CreateWindow(title.c_str(),
        SDL_WINDOWPOS_CENTERED_DISPLAY(o.display), SDL_WINDOWPOS_CENTERED_DISPLAY(o.display),
        o.fullscreen ? bounds.w : o.width, o.fullscreen ? bounds.h : o.height, flags);
    if (!win) {
        std::fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError());
        return 1;
    }
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if (!ctx) {
        std::fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError());
        return 1;
    }
    int vsync_set = SDL_GL_SetSwapInterval(o.vsync);
    if (vsync_set != 0 && o.vsync == -1) vsync_set = SDL_GL_SetSwapInterval(1);
    int vsync_actual = SDL_GL_GetSwapInterval();
    SDL_ShowCursor(SDL_DISABLE);

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, kVertex));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER, kFragment));
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) { std::fprintf(stderr, "program link failed\n"); return 1; }
    glUseProgram(prog);
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    GLint u_frame = glGetUniformLocation(prog, "u_frame");
    GLint u_speed = glGetUniformLocation(prog, "u_speed");
    GLint u_input = glGetUniformLocation(prog, "u_input");
    GLint u_load = glGetUniformLocation(prog, "u_load");
    GLint u_res = glGetUniformLocation(prog, "u_res");
    glUniform1i(u_speed, o.speed);
    glUniform1i(u_load, o.load);

    constexpr int kQueries = 8;  // GPU timer ring; read back kQueries-1 frames late
    std::array<GLuint, kQueries> queries{};
    glGenQueries(kQueries, queries.data());

    std::vector<Row> rows;
    rows.reserve(static_cast<size_t>((o.duration > 0 ? o.duration : 600) * 250) + 16);
    std::vector<std::pair<std::int64_t, int>> inputs;  // (t_ns, pressed)

    int held = 0;  // count of held flash inputs (mouse buttons + space)
    bool running = true;
    const std::int64_t start = now_ns();
    std::int64_t frame = 0;

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            switch (ev.type) {
            case SDL_QUIT: running = false; break;
            case SDL_KEYDOWN:
                if (ev.key.keysym.sym == SDLK_ESCAPE) running = false;
                else if (ev.key.keysym.sym == SDLK_SPACE && !ev.key.repeat) { ++held; inputs.emplace_back(now_ns(), 1); }
                break;
            case SDL_KEYUP:
                if (ev.key.keysym.sym == SDLK_SPACE) { held = held > 0 ? held - 1 : 0; inputs.emplace_back(now_ns(), 0); }
                break;
            case SDL_MOUSEBUTTONDOWN: ++held; inputs.emplace_back(now_ns(), 1); break;
            case SDL_MOUSEBUTTONUP: held = held > 0 ? held - 1 : 0; inputs.emplace_back(now_ns(), 0); break;
            default: break;
            }
        }
        if (o.duration > 0 && double(now_ns() - start) / 1e9 >= o.duration) running = false;
        if (!running) break;

        if (o.fps > 0) {   // --fps: each frame starts on its own time slot (a game capped below the refresh rate)
            const std::int64_t slot = start + std::int64_t(double(frame) * 1e9 / o.fps);
            if (slot > now_ns()) {
                timespec ts{slot / 1'000'000'000, slot % 1'000'000'000};
                clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
            }
        }
        const std::int64_t t_cpu0 = now_ns();
        int w = 0, h = 0;
        SDL_GL_GetDrawableSize(win, &w, &h);
        glViewport(0, 0, w, h);
        glUniform2f(u_res, float(w), float(h));
        glUniform1i(u_frame, int(frame & 0xFFFFFF));
        glUniform1i(u_input, held > 0 ? 1 : 0);

        GLuint q = queries[frame % kQueries];
        glBeginQuery(GL_TIME_ELAPSED, q);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glEndQuery(GL_TIME_ELAPSED);
        const std::int64_t t_cpu1 = now_ns();
        SDL_GL_SwapWindow(win);
        const std::int64_t t_swap = now_ns();

        rows.push_back({frame, t_swap - start, t_cpu1 - t_cpu0, -1, held > 0 ? 1 : 0});
        // Collect the GPU time of the frame kQueries-1 behind, if ready.
        if (frame >= kQueries - 1) {
            std::int64_t old = frame - (kQueries - 1);
            GLuint oq = queries[old % kQueries];
            GLint avail = 0;
            glGetQueryObjectiv(oq, GL_QUERY_RESULT_AVAILABLE, &avail);
            if (avail) {
                GLuint64 ns = 0;
                glGetQueryObjectui64v(oq, GL_QUERY_RESULT, &ns);
                rows[static_cast<size_t>(old)].gpu_ns = std::int64_t(ns);
            }
        }
        ++frame;
    }
    const double elapsed = double(now_ns() - start) / 1e9;

    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    const char* glver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    int dw = 0, dh = 0;
    SDL_GL_GetDrawableSize(win, &dw, &dh);

    std::FILE* f = o.out.empty() ? stdout : std::fopen(o.out.c_str(), "w");
    if (!f) { std::fprintf(stderr, "open %s: %s\n", o.out.c_str(), std::strerror(errno)); return 1; }
    std::fprintf(f,
        "# {\"schema\":\"farpoint.bench.scene/1\",\"label\":\"%s\",\"display_index\":%d,"
        "\"display_name\":\"%s\",\"display_mode\":{\"w\":%d,\"h\":%d,\"refresh_hz\":%d},"
        "\"display_bounds\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d},\"drawable\":{\"w\":%d,\"h\":%d},"
        "\"fullscreen\":%s,\"vsync_requested\":%d,\"vsync_actual\":%d,\"load\":%d,\"speed\":%d,"
        "\"video_driver\":\"%s\",\"gl_renderer\":\"%s\",\"gl_version\":\"%s\","
        "\"frames\":%lld,\"elapsed_s\":%.6f,\"input_transitions\":%zu}\n",
        json_escape(o.label).c_str(), o.display, json_escape(dname ? dname : "").c_str(),
        dm.w, dm.h, dm.refresh_rate, bounds.x, bounds.y, bounds.w, bounds.h, dw, dh,
        o.fullscreen ? "true" : "false", o.vsync, vsync_actual, o.load, o.speed,
        json_escape(SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "").c_str(),
        json_escape(renderer ? renderer : "").c_str(), json_escape(glver ? glver : "").c_str(),
        static_cast<long long>(frame), elapsed, inputs.size());
    for (auto& [t, pressed] : inputs)
        std::fprintf(f, "# input t_ns=%lld pressed=%d\n", static_cast<long long>(t - start), pressed);
    std::fprintf(f, "frame,t_ns,cpu_ns,gpu_ns,input\n");
    for (const Row& r : rows)
        std::fprintf(f, "%lld,%lld,%lld,%lld,%d\n", static_cast<long long>(r.frame),
                     static_cast<long long>(r.t_ns), static_cast<long long>(r.cpu_ns),
                     static_cast<long long>(r.gpu_ns), r.input);
    if (f != stdout) std::fclose(f);

    glDeleteQueries(kQueries, queries.data());
    SDL_GL_DeleteContext(ctx);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
