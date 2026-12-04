#include "Recorder.hpp"
#include "CaptureScheduler.hpp"
#include "AudioCapture.hpp"
#include "../ui/StudioState.hpp"
#include "../imgui_hook/ImGuiManager.hpp"

#include <Geode/loader/Mod.hpp>
#include <Geode/loader/Log.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

namespace {

double nowS() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::wstring w2(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string u8s(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::string q(const std::string& s) {
    std::string r = "\"";
    for (char c : s) { if (c == '"') r += "\\\""; else r += c; }
    r += '"';
    return r;
}

std::string ffPath() {
    auto& st = studioState();
    if (!st.ffmpegPath.empty() && std::filesystem::exists(std::filesystem::path(w2(st.ffmpegPath))))
        return st.ffmpegPath;
    auto b = std::filesystem::path(geode::Mod::get()->getResourcesDir().native()) / "ffmpeg.exe";
    if (std::filesystem::exists(b)) return u8s(b);
    return "ffmpeg";
}

std::string outDir(const std::string& custom) {
    if (!custom.empty()) return custom;
    wchar_t u[260];
    if (GetEnvironmentVariableW(L"USERPROFILE", u, 260) > 0) {
        std::wstring w(u);
        int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
        std::string s(n, 0);
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
        return s + "\\Videos";
    }
    return ".";
}

std::string tsN() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char b[64];
    std::strftime(b, 64, "GDSR_%Y%m%d_%H%M%S", &tm);
    return b;
}

// Gentle pacing ceiling. The old half-second borrow wait turned a slow encoder
// into a fast-stop-fast-stop rollercoaster; one frame interval is plenty.
constexpr int kBorrowCapMs = 16;

constexpr unsigned long long kMinFreeBytes = 256ull * 1024ull * 1024ull;

unsigned long long freeBytesOn(const std::string& dir) {
    ULARGE_INTEGER freeAvail{};
    if (GetDiskFreeSpaceExW(w2(dir).c_str(), &freeAvail, nullptr, nullptr))
        return freeAvail.QuadPart;
    return ~0ull;
}

// Run an ffmpeg command to completion. stdout goes to NUL, stderr is appended to
// `logPath` (or NUL when empty). Returns the exit code, or -1 if the process
// could not be spawned. The command is killed on timeout.
DWORD runProcess(const std::string& cmd, DWORD timeoutMs, const std::string& logPath) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE nulIn = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE nulOut = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE log = INVALID_HANDLE_VALUE;
    if (!logPath.empty()) {
        log = CreateFileW(w2(logPath).c_str(), FILE_APPEND_DATA,
                          FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nulIn;
    si.hStdOutput = nulOut;
    si.hStdError = (log != INVALID_HANDLE_VALUE) ? log : nulOut;

    PROCESS_INFORMATION pi{};
    std::wstring wc = w2(cmd);
    DWORD flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    BOOL ok = CreateProcessW(nullptr, wc.data(), nullptr, nullptr, TRUE, flags,
                             nullptr, nullptr, &si, &pi);
    if (nulIn != INVALID_HANDLE_VALUE) CloseHandle(nulIn);
    if (nulOut != INVALID_HANDLE_VALUE) CloseHandle(nulOut);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) return (DWORD)-1;

    CloseHandle(pi.hThread);
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (wait == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 1); code = 1; }
    CloseHandle(pi.hProcess);
    return code;
}

const char* encoderCodec(int ei) {
    switch (ei) {
        case 1: return "h264_nvenc";
        case 2: return "h264_amf";
        case 3: return "h264_qsv";
        case 4: return "mjpeg";
        default: return "libx264";
    }
}

const char* encoderLabel(int ei) {
    switch (ei) {
        case 1: return "NVENC";
        case 2: return "AMF";
        case 3: return "QSV";
        case 4: return "MJPEG";
        default: return "x264";
    }
}

// Probe one hardware encoder with a one-frame null encode. Cached for the
// session: the first check may take a second while the GPU driver initialises.
std::mutex g_probeMtx;
std::map<int, bool> g_probeCache;

} // namespace

Recorder& Recorder::get() { static Recorder inst; return inst; }

Recorder::~Recorder() {
    m_running.store(false);
    m_queueCv.notify_all();
    m_spaceCv.notify_all();
    if (m_worker.joinable()) m_worker.join();
    if (m_finalizeThread.joinable()) m_finalizeThread.join();
    stopFfmpeg();
    AudioCapture::get().stop();
    endTimer();
}

bool Recorder::encoderAvailable(int encoder) {
    if (encoder <= 0 || encoder >= 5) return true;   // x264 always; invalid -> x264
    if (encoder == 4) return true;                   // MJPEG is built into every build
    {
        std::lock_guard<std::mutex> lk(g_probeMtx);
        auto it = g_probeCache.find(encoder);
        if (it != g_probeCache.end()) return it->second;
    }

    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring logW = std::wstring(tmp) + L"gdsr_encoder_probe.log";
    int n = WideCharToMultiByte(CP_UTF8, 0, logW.c_str(), (int)logW.size(), nullptr, 0, nullptr, nullptr);
    std::string logPath(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, logW.c_str(), (int)logW.size(), logPath.data(), n, nullptr, nullptr);
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(logW), ec);

    std::ostringstream cmd;
    cmd << q(ffPath())
        << " -hide_banner -loglevel error -y -f lavfi -i color=c=black:s=256x256:r=1"
        << " -frames:v 1 -pix_fmt yuv420p -c:v " << encoderCodec(encoder)
        << " -f null -";
    DWORD code = runProcess(cmd.str(), 12000, logPath);

    // If lavfi is unavailable the probe can't run; assume the encoder exists and
    // let the real capture attempt surface a meaningful error instead.
    bool unavailableToolchain = false;
    if (code != 0) {
        std::error_code e2;
        auto sz = std::filesystem::file_size(std::filesystem::path(logW), e2);
        if (!e2 && sz > 0 && sz < (1u << 20)) {
            std::string text;
            text.resize((size_t)sz);
            FILE* f = nullptr;
            if (_wfopen_s(&f, logW.c_str(), L"rb") == 0 && f) {
                fread(text.data(), 1, text.size(), f);
                fclose(f);
            }
            if (text.find("Unknown input format") != std::string::npos ||
                text.find("lavfi") != std::string::npos) {
                unavailableToolchain = true;
            }
        }
    }
    std::filesystem::remove(std::filesystem::path(logW), ec);

    bool ok = (code == 0) || unavailableToolchain;
    {
        std::lock_guard<std::mutex> lk(g_probeMtx);
        g_probeCache[encoder] = ok;
    }
    geode::log::info("GDSR: encoder {} probe -> {}", encoderLabel(encoder), ok ? "available" : "unavailable");
    return ok;
}

float Recorder::seconds() const {
    double s = m_startTs.load();
    return (m_running.load() && s > 0.0) ? (float)(nowS() - s) : 0.0f;
}

int Recorder::queuedFrames() const {
    std::lock_guard<std::mutex> lk(m_queueMutex);
    return (int)m_frameQueue.size();
}

std::string Recorder::lastError() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_lastError;
}

void Recorder::setLastError(std::string error) {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    m_lastError = std::move(error);
}

void Recorder::beginTimer() {
    if (!m_timerActive.exchange(true)) timeBeginPeriod(1);
}

void Recorder::endTimer() {
    if (m_timerActive.exchange(false)) timeEndPeriod(1);
}

bool Recorder::startFfmpeg() {
    stopFfmpeg();
    auto& st = studioState();
    int qv = std::clamp(st.quality, 0, 51);
    int br = st.bitrateKbps > 0 ? st.bitrateKbps : 4000;
    int fps = m_fps > 0 ? m_fps : 60;

    int ei = (int)st.videoEncoder;
    if (ei < 0 || ei > 4) ei = 0;
    if (ei != 0 && ei != 4 && !encoderAvailable(ei)) {
        geode::log::warn("GDSR: {} is not available on this machine, falling back to x264", encoderLabel(ei));
        ei = 0;
    }
    bool isMjpeg = (ei == 4);

    // Rows are bottom-up (OpenGL convention; the D3D11 backend flips its
    // top-down readback to match). Flip back in ffmpeg. Crop to even dimensions
    // so yuv420p never fails on an odd-sized window.
    std::string vf = "vflip";
    if (st.outWidth > 0 && st.outHeight > 0 && (st.outWidth != m_capW || st.outHeight != m_capH)) {
        vf += ",scale=" + std::to_string(st.outWidth) + ":" + std::to_string(st.outHeight) + ":flags=fast_bilinear";
    }
    vf += ",crop=trunc(iw/2)*2:trunc(ih/2)*2";
    vf += isMjpeg ? ",format=yuvj420p" : ",format=yuv420p";

    std::ostringstream ec;
    RateControl rc = st.rateControl;
    switch (ei) {
        case 1: { // NVENC
            ec << "-c:v h264_nvenc -preset p1 -tune ll -bf 0";
            switch (rc) {
                case RateControl::CQP:  ec << " -rc constqp -qp " << qv; break;
                case RateControl::CBR:  ec << " -rc cbr -b:v " << br << "k -maxrate " << br << "k -bufsize " << br * 2 << "k"; break;
                case RateControl::QVBR: ec << " -rc vbr -cq " << qv << " -b:v " << br << "k -maxrate " << br << "k"; break;
                default:                ec << " -rc vbr -cq " << qv << " -b:v " << br << "k"; break;
            }
            break;
        }
        case 2: { // AMF
            ec << "-c:v h264_amf -usage ultralowlatency -quality speed";
            switch (rc) {
                case RateControl::CQP: ec << " -rc cqp -qp_i " << qv << " -qp_p " << qv; break;
                case RateControl::CBR: ec << " -rc cbr -b:v " << br << "k"; break;
                default:               ec << " -rc vbr_peak -b:v " << br << "k"; break;
            }
            break;
        }
        case 3: { // QSV
            ec << "-c:v h264_qsv -preset veryfast -look_ahead 0";
            switch (rc) {
                case RateControl::CBR: ec << " -b:v " << br << "k -maxrate " << br << "k"; break;
                default:               ec << " -global_quality " << qv; break;
            }
            break;
        }
        case 4:
            ec << "-c:v mjpeg -q:v " << std::clamp(qv / 2 + 2, 2, 31) << " -huffman optimal";
            break;
        default: { // x264
            ec << "-c:v libx264 -preset ultrafast -tune zerolatency";
            std::string params = "keyint=" + std::to_string(fps * 2) +
                                 ":min-keyint=" + std::to_string(fps) + ":scenecut=0";
            switch (rc) {
                case RateControl::CBR:
                    params += ":nal-hrd=cbr";
                    ec << " -b:v " << br << "k -minrate " << br << "k -maxrate " << br
                       << "k -bufsize " << br * 2 << "k";
                    break;
                case RateControl::VBR:
                case RateControl::QVBR:
                case RateControl::CQVBR:
                    ec << " -crf " << qv << " -maxrate " << br << "k -bufsize " << br * 2 << "k";
                    break;
                default:
                    ec << " -crf " << qv;
                    break;
            }
            ec << " -x264-params " << params;
            break;
        }
    }

    std::ostringstream cmd;
    cmd << q(ffPath()) << " -hide_banner -loglevel error -y "
        << "-f rawvideo -pix_fmt " << (m_inputBGRA ? "bgra" : "rgba") << ' '
        << "-video_size " << m_capW << 'x' << m_capH << ' '
        << "-framerate " << fps << " -i - "
        << "-vf " << q(vf) << ' ' << ec.str() << ' '
        << "-r " << fps; if (!isMjpeg) cmd << " -fps_mode cfr";
    cmd << " -an -f matroska " << q(m_videoTmpFile);

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    DWORD pipeBuffer = (DWORD)std::min<size_t>(
        std::max<size_t>(m_frameBytes * 2, 1u << 20), 64ull * 1024ull * 1024ull);
    if (!CreatePipe(&rd, &wr, &sa, pipeBuffer)) { setLastError("pipe failed"); return false; }
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);

    HANDLE nulOut = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE log = CreateFileW(w2(m_ffmpegLogFile).c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    si.hStdOutput = nulOut;
    si.hStdError = (log != INVALID_HANDLE_VALUE) ? log : nulOut;

    PROCESS_INFORMATION pi{};
    std::wstring wc = w2(cmd.str());
    DWORD flags = CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS;
    BOOL ok = CreateProcessW(nullptr, wc.data(), nullptr, nullptr, TRUE, flags,
                             nullptr, nullptr, &si, &pi);
    CloseHandle(rd);
    if (nulOut != INVALID_HANDLE_VALUE) CloseHandle(nulOut);
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (!ok) {
        CloseHandle(wr);
        setLastError("ffmpeg failed to start (see " + m_ffmpegLogFile + ")");
        return false;
    }
    CloseHandle(pi.hThread);
    {
        std::lock_guard<std::mutex> lk(m_ffmpegMutex);
        m_ffmpegProc = pi.hProcess;
        m_ffmpegStdinWr = wr;
    }
    geode::log::info("GDSR: encoder={} rc={} q={} bitrate={}k {}x{}@{}",
                     encoderLabel(ei), (int)rc, qv, br, m_capW, m_capH, fps);
    return true;
}

void Recorder::stopFfmpeg() {
    std::lock_guard<std::mutex> lk(m_ffmpegMutex);
    // rawvideo input finishes when stdin is closed. Do not write "q" here,
    // because ffmpeg would interpret it as a couple of corrupted pixel bytes.
    if (m_ffmpegStdinWr) { CloseHandle((HANDLE)m_ffmpegStdinWr); m_ffmpegStdinWr = nullptr; }
    if (m_ffmpegProc) {
        DWORD wait = WaitForSingleObject((HANDLE)m_ffmpegProc, 120000);
        DWORD e = 0;
        GetExitCodeProcess((HANDLE)m_ffmpegProc, &e);
        if (wait == WAIT_TIMEOUT || e == STILL_ACTIVE) TerminateProcess((HANDLE)m_ffmpegProc, 0);
        CloseHandle((HANDLE)m_ffmpegProc);
        m_ffmpegProc = nullptr;
    }
}

void Recorder::tick() {
    HANDLE proc = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_ffmpegMutex);
        proc = (HANDLE)m_ffmpegProc;
    }
    if (!m_running.load() || !proc) return;
    if (WaitForSingleObject(proc, 0) != WAIT_OBJECT_0) return;

    DWORD e = 0;
    GetExitCodeProcess(proc, &e);
    {
        std::lock_guard<std::mutex> lk(m_ffmpegMutex);
        if (m_ffmpegStdinWr) { CloseHandle((HANDLE)m_ffmpegStdinWr); m_ffmpegStdinWr = nullptr; }
        if (m_ffmpegProc) { CloseHandle((HANDLE)m_ffmpegProc); m_ffmpegProc = nullptr; }
    }
    m_running.store(false);
    m_finalizing.store(false);
    m_saveProgress.store(100);
    m_queueCv.notify_all();
    m_spaceCv.notify_all();
    endTimer();
    AudioCapture::get().stop();

    std::string msg = "ffmpeg stopped unexpectedly (code " + std::to_string(e) + ")";
    if (!m_ffmpegLogFile.empty()) msg += "; see " + m_ffmpegLogFile;
    setLastError(msg);
    geode::log::error("GDSR: {}", msg);
}

bool Recorder::writePipe(const unsigned char* d, size_t bytes) {
    HANDLE stdinWr = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_ffmpegMutex);
        stdinWr = (HANDLE)m_ffmpegStdinWr;
    }
    if (!stdinWr || !d || bytes == 0) return false;
    const unsigned char* p = d;
    size_t left = bytes;
    while (left > 0) {
        DWORD chunk = (DWORD)(left > (1u << 20) ? (1u << 20) : left);
        DWORD written = 0;
        if (!WriteFile(stdinWr, p, chunk, &written, nullptr) || written == 0) return false;
        p += written;
        left -= written;
    }
    return true;
}

bool Recorder::submitFrame(gdr::PixelBuffer pixels, int w, int h, int repeat) {
    if (!m_running.load() || !pixels || pixels->size() != m_frameBytes ||
        w != m_capW || h != m_capH) return false;
    if (repeat < 1) repeat = 1;

    std::unique_lock<std::mutex> lk(m_queueMutex);
    if (m_frameQueue.size() >= kMaxQueued) {
        if (m_borrowFps) {
            // Gentle pacing: wait in small slices, capped at ~one frame interval.
            using namespace std::chrono;
            const auto deadline = steady_clock::now() + milliseconds(kBorrowCapMs);
            while (m_running.load() && m_frameQueue.size() >= kMaxQueued &&
                   steady_clock::now() < deadline) {
                m_spaceCv.wait_for(lk, milliseconds(2), [this] {
                    return !m_running.load() || m_frameQueue.size() < kMaxQueued;
                });
            }
            if (!m_running.load()) return false;
        }
        if (m_frameQueue.size() >= kMaxQueued) {
            // Still full: extend the newest queued frame instead of growing the
            // queue. Keeps memory flat and preserves wall-clock duration.
            if (!m_frameQueue.empty()) m_frameQueue.back().repeat += repeat;
            m_droppedFrames.fetch_add(repeat);
            return true;
        }
    }
    m_frameQueue.push_back(QueuedFrame{std::move(pixels), repeat});
    lk.unlock();
    m_queueCv.notify_one();
    return true;
}

bool Recorder::submitFrame(const unsigned char* data, size_t bytes, int w, int h, int repeat) {
    if (!m_running.load() || !data || bytes != m_frameBytes || w != m_capW || h != m_capH) return false;
    auto copy = std::make_shared<std::vector<unsigned char>>(data, data + bytes);
    return submitFrame(std::move(copy), w, h, repeat);
}

bool Recorder::start(HWND hwnd) {
    if (m_finalizeThread.joinable()) m_finalizeThread.join();
    if (m_running.load()) return true;
    if (m_finalizing.load()) { setLastError("Saving previous..."); return false; }
    setLastError("");
    if (!hwnd) { setLastError("No window"); return false; }
    if (m_worker.joinable()) m_worker.join();

    auto& st = studioState();
    m_fps = st.recFps > 0 ? st.recFps : 60;
    if (m_fps < 1) m_fps = 1;
    if (m_fps > 300) m_fps = 300;
    m_hwnd = hwnd;

    ImGuiManager::get().ensureCaptureReady();
    ImGuiManager::get().plannedRecordSize(m_capW, m_capH);
    m_srcX = 0; m_srcY = 0;
    if (m_capW <= 0 || m_capH <= 0) { setLastError("Bad capture dimensions"); return false; }

    // Bring up the capture backend now (render thread, GL/EGL current) and take
    // the actual pixel byte order from it so -pix_fmt always matches.
    gdr::CaptureScheduler::get().prepare();
    m_inputBGRA = gdr::CaptureScheduler::get().isBGRA();
    m_borrowFps = st.borrowFpsFromGame;

    std::string dir = outDir(st.outputDir);
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(w2(dir)), ec);
    if (ec) { setLastError("Cannot create output folder: " + dir); return false; }

    unsigned long long freeB = freeBytesOn(dir);
    if (freeB != ~0ull && freeB < kMinFreeBytes) {
        setLastError("Not enough disk space in " + dir + " (need at least 256 MB)");
        return false;
    }

    m_baseFile = dir + "\\" + tsN();
    m_outFile = m_baseFile + ".mp4";
    m_videoTmpFile = m_baseFile + ".video.mkv";
    m_ffmpegLogFile = m_baseFile + ".ffmpeg.log";
    std::filesystem::remove(std::filesystem::path(w2(m_ffmpegLogFile)), ec);

    // Audio is always captured to WAVs and muxed at stop. Video is always a
    // temporary MKV so an interrupted recording is still playable/recoverable.
    m_audioOn = st.audioDesktopEnabled || st.audioMicEnabled;
    m_audioBitrate = st.audioBitrateKbps > 0 ? st.audioBitrateKbps : 192;
    if (m_audioOn) {
        m_audioTmpBase = m_baseFile + ".audio";
        m_audioTmpMix  = m_audioTmpBase + ".mix.wav";
        m_audioTmpGame = m_audioTmpBase + ".game.wav";
        m_audioTmpMic  = m_audioTmpBase + ".mic.wav";
    } else {
        m_audioTmpBase.clear(); m_audioTmpMix.clear(); m_audioTmpGame.clear(); m_audioTmpMic.clear();
    }

    m_frameBytes = (size_t)m_capW * m_capH * 4;
    {
        std::lock_guard<std::mutex> lk(m_queueMutex);
        m_frameQueue.clear();
    }
    m_droppedFrames.store(0);
    m_startTs.store(0.0);
    m_writtenFrames.store(0);
    m_saveProgress.store(0);
    m_workerDone.store(true);

    if (!startFfmpeg()) return false;

    // Arm audio capture. Audio failing never aborts the recording — we fall back
    // to a video-only result at mux time.
    if (m_audioOn) {
        auto& ac = AudioCapture::get();
        ac.setDesktopDeviceId(w2(st.desktopDeviceId));
        ac.setMicDeviceId(w2(st.micDeviceId));
        ac.setDesktopEnabled(st.audioDesktopEnabled);
        ac.setMicEnabled(st.audioMicEnabled);
        ac.setDesktopVolume(st.audioDesktopVol);
        ac.setMicVolume(st.audioMicVol);
        ac.setDesktopMuted(st.audioDesktopMuted);
        ac.setMicMuted(st.audioMicMuted);
        if (!ac.start(w2(m_audioTmpBase))) {
            geode::log::warn("GDSR: audio capture failed to start, recording video-only");
            m_audioOn = false;
            m_audioTmpBase.clear(); m_audioTmpMix.clear(); m_audioTmpGame.clear(); m_audioTmpMic.clear();
        }
    }

    beginTimer();
    m_startTs.store(nowS());
    m_workerDone.store(false);
    m_running.store(true);
    m_worker = std::thread(&Recorder::workerLoop, this);
    geode::log::info("GDSR: recording {}x{} {}fps input={} audio={} -> {}",
                     m_capW, m_capH, m_fps, m_inputBGRA ? "bgra" : "rgba", m_audioOn, m_outFile);
    return true;
}

void Recorder::workerLoop() {
    for (;;) {
        QueuedFrame frame;
        {
            std::unique_lock<std::mutex> lk(m_queueMutex);
            m_queueCv.wait(lk, [this] { return !m_running.load() || !m_frameQueue.empty(); });
            if (m_frameQueue.empty()) {
                if (!m_running.load()) break;
                continue;
            }
            frame = std::move(m_frameQueue.front());
            m_frameQueue.pop_front();
        }
        m_spaceCv.notify_one();

        const unsigned char* ptr = frame.data ? frame.data->data() : nullptr;
        const size_t bytes = frame.data ? frame.data->size() : 0;
        for (int i = 0; i < frame.repeat; ++i) {
            if (!writePipe(ptr, bytes)) {
                if (m_running.load()) setLastError("ffmpeg pipe write failed");
                m_running.store(false);
                m_queueCv.notify_all();
                m_spaceCv.notify_all();
                m_workerDone.store(true);
                return;
            }
            m_writtenFrames.fetch_add(1);
        }
    }
    m_workerDone.store(true);
}

void Recorder::finalizeStop() {
    // Let the worker drain the bounded tail (normally instant). If it is stuck
    // writing because ffmpeg wedged, close the pipe to unblock it after a short
    // grace period rather than hanging the save forever.
    for (int i = 0; i < 400 && !m_workerDone.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

    if (!m_workerDone.load()) {
        std::lock_guard<std::mutex> lk(m_ffmpegMutex);
        if (m_ffmpegStdinWr) { CloseHandle((HANDLE)m_ffmpegStdinWr); m_ffmpegStdinWr = nullptr; }
    }
    if (m_worker.joinable()) m_worker.join();

    m_saveProgress.store(35);
    stopFfmpeg();
    AudioCapture::get().stop();

    m_saveProgress.store(60);
    bool muxed = runMux(m_audioOn);
    if (!muxed && m_audioOn) {
        geode::log::warn("GDSR: mux with audio failed ({}), retrying video-only", lastError());
        muxed = runMux(false);
    }

    std::error_code ec;
    if (muxed) {
        std::filesystem::remove(std::filesystem::path(w2(m_videoTmpFile)), ec);
        if (m_audioOn) {
            for (const std::string* w : {&m_audioTmpMix, &m_audioTmpGame, &m_audioTmpMic})
                if (!w->empty()) std::filesystem::remove(std::filesystem::path(w2(*w)), ec);
        }
        if (!m_ffmpegLogFile.empty())
            std::filesystem::remove(std::filesystem::path(w2(m_ffmpegLogFile)), ec);
    } else {
        // Keep the streamable MKV instead of losing the recording. The audio WAVs
        // are kept too, so the user can remux manually.
        std::filesystem::remove(std::filesystem::path(w2(m_outFile)), ec);
        std::string fallback = m_baseFile + ".mkv";
        std::filesystem::rename(std::filesystem::path(w2(m_videoTmpFile)),
                                std::filesystem::path(w2(fallback)), ec);
        if (!ec) {
            std::lock_guard<std::mutex> lk(m_stateMutex);
            m_outFile = fallback;
        }
        geode::log::warn("GDSR: remux failed; kept {}", m_outFile);
    }

    m_saveProgress.store(95);
    endTimer();
    m_capW = m_capH = 0;
    m_frameBytes = 0;
    m_finalizing.store(false);
    m_saveProgress.store(100);
    geode::log::info("GDSR: recording saved -> {}", m_outFile);
}

void Recorder::stop() {
    if (!m_running.load()) {
        if (m_worker.joinable()) m_worker.join();
        if (m_finalizeThread.joinable()) m_finalizeThread.join();
        return;
    }
    if (m_finalizeThread.joinable()) m_finalizeThread.join();
    m_saveProgress.store(5);
    m_running.store(false);
    m_finalizing.store(true);
    gdr::CaptureScheduler::get().endRecording();
    // Deliberately do NOT clear the queue: the worker drains the tail so the end
    // of the recording is not lost. No new frames can be submitted (running=false).
    m_queueCv.notify_all();
    m_spaceCv.notify_all();
    m_finalizeThread = std::thread(&Recorder::finalizeStop, this);
}

bool Recorder::runMux(bool includeAudio) {
    if (m_videoTmpFile.empty()) { setLastError("mux: missing temp"); return false; }
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(w2(m_videoTmpFile)), ec)) {
        setLastError("mux: no video");
        return false;
    }
    std::filesystem::remove(std::filesystem::path(w2(m_outFile)), ec);

    // Inputs in a FIXED order so OUTPUT audio-stream indices are stable:
    //   a:0 = mix (Game + Mic) -> default track, a:1 = game, a:2 = mic.
    struct Track { const std::string* path; const char* title; };
    const Track wanted[3] = {
        { &m_audioTmpMix,  "Game + Mic (Mix)" },
        { &m_audioTmpGame, "Game" },
        { &m_audioTmpMic,  "Mic" },
    };
    std::vector<Track> present;
    if (includeAudio) {
        for (const auto& t : wanted)
            if (!t.path->empty() && std::filesystem::exists(std::filesystem::path(w2(*t.path)), ec))
                present.push_back(t);
    }

    double offsetSec = (double)studioState().audioSyncMs / 1000.0;
    std::ostringstream cmd;
    cmd << q(ffPath()) << " -hide_banner -loglevel error -y -i " << q(m_videoTmpFile) << ' ';
    for (const auto& t : present) {
        if (offsetSec != 0.0)
            cmd << "-itsoffset " << std::fixed << std::setprecision(3) << offsetSec << ' ';
        cmd << "-i " << q(*t.path) << ' ';
    }
    cmd << "-map 0:v:0 ";
    for (size_t i = 0; i < present.size(); ++i) cmd << "-map " << (i + 1) << ":a:0 ";
    cmd << "-c:v copy ";
    if (!present.empty()) cmd << "-c:a aac -b:a " << m_audioBitrate << "k ";
    for (size_t i = 0; i < present.size(); ++i)
        cmd << "-metadata:s:a:" << i << ' ' << q(std::string("title=") + present[i].title)
            << " -metadata:s:a:" << i << " language=eng ";
    for (size_t i = 0; i < present.size(); ++i)
        cmd << "-disposition:a:" << i << ' ' << (i == 0 ? "default" : "0") << ' ';
    if (!present.empty()) cmd << "-shortest ";
    cmd << q(m_outFile);

    double vidSecs = (double)m_writtenFrames.load() / (double)(m_fps > 0 ? m_fps : 60);
    DWORD timeoutMs = (DWORD)std::min(30.0 * 60.0 * 1000.0, std::max(120000.0, vidSecs * 4000.0));
    DWORD code = runProcess(cmd.str(), timeoutMs, m_ffmpegLogFile);
    if (code != 0) {
        setLastError("mux: ffmpeg code " + std::to_string((long long)code) +
                     (m_ffmpegLogFile.empty() ? "" : " (see " + m_ffmpegLogFile + ")"));
        return false;
    }
    return true;
}
