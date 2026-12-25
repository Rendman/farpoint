// Farpoint session protocol, version 1 (M2). Shared by the host service and the client.
//
// Two channels between one client (Farstation) and one host:
//
//  * Control: TCP, client connects to the host on FP_CONTROL_PORT, TCP_NODELAY.
//    Newline-terminated text messages, "TYPE key=value key=value ...", values
//    without spaces. Session setup, keyframe requests, clock sync, stats and
//    input all travel here, so input is ordered and never lost.
//
//  * Video: UDP from the host to the client's udp_port. One H.264 access unit
//    (one encoded frame of one output) is split into packets of at most
//    FP_MAX_PAYLOAD bytes, each with a VideoHeader. No retransmission: a frame
//    with a missing packet is dropped by the client, which asks for a keyframe.
//    Justified by the measured bench LAN only (ADR 0001).
//
//  * Audio: UDP to the same udp_port, one Opus packet per datagram with an
//    AudioHeader (magic FPA1). Each packet carries the host CLOCK_MONOTONIC time
//    at which its first sample was played into the host's virtual sink, on the
//    same clock as the video commit times, so the client can play it in step with
//    the video. A lost packet is concealed (Opus PLC) by the client.
//
// Session setup (client -> host unless noted):
//   HELLO version=1 udp_port=P client=NAME [audio=opus]
//   MONITOR index=I id=EDIDSERIAL conn=DP-1 w=2560 h=1440 mhz=59951   (one per monitor, left to right)
//   READY
//   host -> WELCOME version=1 session=ID
//   host -> STREAM id=S output=K monitor=I w=1920 h=1080 mhz=60000 codec=h264   (one per accepted monitor)
//   host -> AUDIO codec=opus rate=48000 channels=2 frame=240 sink_latency_us=N   (if the client asked for audio)
//   host -> GO
// Running:
//   KEYFRAME stream=S reason=WORD          client asks for an IDR (start, loss, decoder error)
//   PING t=CLIENT_NS  /  host -> PONG t=CLIENT_NS h=HOST_NS     common clock (offset from min RTT)
//   STATS stream=S ...                      client's per-second counters, logged by the host
//   KEY code=C value=0|1|2                  evdev key/button codes (linux/input-event-codes.h)
//   REL dx=X dy=Y                           relative pointer motion
//   WHEEL v=N h=N                           wheel clicks (REL_WHEEL / REL_HWHEEL)
//   RELEASE_ALL reason=WORD                 client lost a device or the user escaped
//   BYE reason=WORD                         either side
// The host releases every held key and button when the control connection ends.
#pragma once

#ifdef _WIN32
#include "farpoint_platform.h"   // QueryPerformanceCounter
#endif
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <time.h>

namespace fp {

constexpr int PROTO_VERSION = 3;   // 2: TLS control connection, pairing; 3: encrypted media (payload size)
constexpr uint16_t CONTROL_PORT = 47100;
constexpr uint32_t VIDEO_MAGIC = 0x31565046;  // "FPV1" little-endian
constexpr size_t MAX_DATAGRAM = 1400;         // well under the bench MTU (1500)

enum VideoFlags : uint16_t { VF_KEYFRAME = 1, VF_ENCRYPTED = 2 };   // encrypted: AES-128-GCM payload + 16-byte tag

#pragma pack(push, 1)
struct VideoHeader {          // little-endian on the wire (both ends are x86-64)
    uint32_t magic;
    uint8_t version;
    uint8_t stream;
    uint16_t flags;
    uint32_t frame;           // per-stream frame number, +1 per encoded frame
    uint16_t index;           // packet index within the frame
    uint16_t count;           // packets in the frame
    uint32_t frame_bytes;     // total access-unit size
    uint64_t host_ts_ns;      // host CLOCK_MONOTONIC when the frame was committed by the compositor
    uint32_t output_seq;      // farpoint-drm sequence of the source frame (tracing)
};
struct AudioHeader {          // little-endian on the wire
    uint32_t magic;           // AUDIO_MAGIC
    uint8_t version;
    uint8_t channels;
    uint16_t samples;         // per channel in this packet (48 kHz)
    uint32_t seq;             // +1 per packet; a gap means lost packets
    uint32_t flags;           // AF_*
    uint64_t host_ts_ns;      // host CLOCK_MONOTONIC when the first sample was played into the virtual sink
};
#pragma pack(pop)
static_assert(sizeof(VideoHeader) == 32);
static_assert(sizeof(AudioHeader) == 24);
constexpr uint32_t AUDIO_MAGIC = 0x31415046;  // "FPA1" little-endian
enum AudioFlags : uint32_t { AF_DISCONTINUITY = 1,    // timeline restarted (sink resumed after idle)
                              AF_ENCRYPTED = 2 };       // as VF_ENCRYPTED
constexpr int AUDIO_RATE = 48000, AUDIO_CHANNELS = 2, AUDIO_FRAME = 240;   // 5 ms Opus frames
// Microphone (client -> host): AudioHeader with MIC_MAGIC, mono 10 ms Opus frames, always encrypted
// (AF_ENCRYPTED), sent while the host's virtual microphone is in use (MIC on=1).
constexpr uint32_t MIC_MAGIC = 0x314D5046;    // "FPM1" little-endian
constexpr int MIC_CHANNELS = 1, MIC_FRAME = 480;
constexpr size_t MEDIA_TAG = 16;                             // GCM tag after an encrypted payload
constexpr size_t MAX_PAYLOAD = MAX_DATAGRAM - sizeof(VideoHeader) - MEDIA_TAG;   // same layout encrypted or not

#ifdef _WIN32
// QueryPerformanceCounter in ns: the clock of DXGI present times and WASAPI capture positions.
inline uint64_t qpc_to_ns(uint64_t c) {
    static const uint64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return uint64_t(f.QuadPart); }();
    return c / freq * 1000000000ull + c % freq * 1000000000ull / freq;
}
inline uint64_t mono_ns() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return qpc_to_ns(uint64_t(c.QuadPart));
}
#else
inline uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}
#endif

// One control message: TYPE plus key=value pairs.
struct Msg {
    std::string type;
    std::map<std::string, std::string> kv;

    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = kv.find(k);
        return it == kv.end() ? def : it->second;
    }
    long long num(const std::string& k, long long def = 0) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : std::strtoll(it->second.c_str(), nullptr, 10);
    }
};

inline Msg parse_msg(const std::string& line) {
    Msg m;
    size_t i = 0, n = line.size();
    while (i < n && line[i] != ' ') m.type += line[i++];
    while (i < n) {
        while (i < n && line[i] == ' ') ++i;
        size_t start = i;
        while (i < n && line[i] != ' ') ++i;
        std::string tok = line.substr(start, i - start);
        size_t eq = tok.find('=');
        if (eq != std::string::npos) m.kv[tok.substr(0, eq)] = tok.substr(eq + 1);
    }
    return m;
}

// Splits a TCP byte stream into lines.
class LineReader {
public:
    void feed(const char* data, size_t len) { buf_.append(data, len); }
    bool next(std::string& line) {
        size_t nl = buf_.find('\n');
        if (nl == std::string::npos) return false;
        line = buf_.substr(0, nl);
        buf_.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return true;
    }
    size_t pending() const { return buf_.size(); }

private:
    std::string buf_;
};

}  // namespace fp
