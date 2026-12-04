#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "CaptureScheduler.hpp"   // gdr::PixelBuffer

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// Encode pipeline. Receives already-captured BGRA/RGBA frames (the heavy GPU
// readback now happens in gdr::CaptureScheduler, off the render thread) and
// streams them to a bundled ffmpeg over an anonymous pipe on a worker thread.
//
// Frames are shared pixel buffers, so a repeated/last-good frame is a pointer
// copy rather than a multi-megabyte memcpy on the render thread.
//
// Crash safety: video is written to a temporary Matroska (.mkv) file, which is
// streamable and survives an interrupted write. At stop the temp is remuxed
// (stream copy) into the final MP4, adding the captured audio tracks. If the
// remux fails the .mkv is kept as the result instead of losing the recording.
//
// Backpressure: the frame queue is bounded (kMaxQueued). When the encoder falls
// behind, a new frame is NOT pushed — instead the newest queued frame's
// repeat-count is bumped, so memory stays flat and the wall-clock duration is
// preserved (the segment becomes a brief freeze, never a speed-up / crash).
// In "borrow FPS" mode the render thread is paced gently (a few ms, never the
// old half-second stall) before that fallback kicks in.
class Recorder {
public:
    static Recorder& get();
    ~Recorder();

    bool start(HWND hwnd);
    void stop();

    bool  isRecording()  const { return m_running.load(); }
    bool  isFinalizing() const { return m_finalizing.load(); }
    int   saveProgress() const { return m_saveProgress.load(); }
    float seconds() const;
    void  tick();
    void  setInputPixelFormat(bool bgra) { m_inputBGRA = bgra; }

    // Zero-copy submit: the render thread hands the shared pixel buffer straight
    // to the encode queue. `repeat` is the number of identical output frames to
    // emit for this capture (catch-up after a missed capture tick).
    bool submitFrame(gdr::PixelBuffer pixels, int w, int h, int repeat = 1);
    // Copying submit (kept for compatibility / callers that only have bytes).
    bool submitFrame(const unsigned char* data, size_t bytes, int w, int h, int repeat = 1);

    // True if the given VideoEncoder index (0=x264, 1=NVENC, 2=AMF, 3=QSV,
    // 4=MJPEG) can actually be initialised on this machine. Results are cached;
    // the first call for a hardware encoder runs a tiny ffmpeg probe, so call it
    // from the settings UI rather than mid-gameplay.
    static bool encoderAvailable(int encoder);

    // ---- live stats for the UI ----
    long long droppedFrames() const { return m_droppedFrames.load(); }
    long long writtenFrames() const { return m_writtenFrames.load(); }
    int       queuedFrames()  const;

    bool                 m_fbReady = false;
    std::mutex           m_fbMutex;

    std::string lastError() const;
    const std::string& outputFile() const { return m_outFile; }

private:
    Recorder() = default;
    void workerLoop();
    void finalizeStop();
    bool startFfmpeg();
    void stopFfmpeg();
    bool writePipe(const unsigned char* d, size_t bytes);
    void setLastError(std::string error);
    void beginTimer();
    void endTimer();
    // Second ffmpeg pass: remux the temporary MKV (+ optional captured WAVs)
    // into the final MP4 (-c:v copy, audio -> AAC). Returns false on failure.
    bool runMux(bool includeAudio);

    static constexpr size_t kMaxQueued = 8;   // deeper encode queue rides out brief
                                              // encoder stalls without back-pressuring GD

    HWND m_hwnd = nullptr;
    int m_srcX = 0, m_srcY = 0, m_srcW = 0, m_srcH = 0;
    int m_capW = 0, m_capH = 0, m_fps = 60, m_pipeFps = 30;
    size_t m_frameBytes = 0;
    bool m_inputBGRA = true;
    bool m_borrowFps = true;   // gently pace the render thread when the encoder
                               // is behind instead of dropping / freezing frames

    struct QueuedFrame {
        gdr::PixelBuffer data;
        int repeat = 1;
    };

    std::thread m_worker;
    std::thread m_finalizeThread;
    mutable std::mutex m_queueMutex;
    std::condition_variable m_queueCv;  // wakes the encoder worker (new frame)
    std::condition_variable m_spaceCv;  // wakes a blocked submit (queue drained)
    std::deque<QueuedFrame> m_frameQueue;
    std::atomic<long long> m_droppedFrames{0};
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_finalizing{false};
    std::atomic<bool> m_workerDone{true};
    std::atomic<long long> m_writtenFrames{0};
    std::atomic<int> m_saveProgress{0};
    std::atomic<double> m_startTs{0.0};
    std::atomic<bool> m_timerActive{false};

    mutable std::mutex m_stateMutex;
    std::string m_lastError;
    std::string m_baseFile;       // <dir>\GDSR_<stamp>
    std::string m_outFile;        // final MP4 (or kept .mkv if the remux failed)
    std::string m_videoTmpFile;   // temporary Matroska (.mkv)
    std::string m_ffmpegLogFile;  // stderr of the capture ffmpeg process
    std::string m_audioTmpBase;   // stem passed to AudioCapture (empty when no audio)
    std::string m_audioTmpMix;    // <base>.mix.wav  (game+mic, default track)
    std::string m_audioTmpGame;   // <base>.game.wav (desktop only)
    std::string m_audioTmpMic;    // <base>.mic.wav  (mic only)
    bool m_audioOn = false;       // an audio source was armed for this recording
    int  m_audioBitrate = 192;
    mutable std::mutex m_ffmpegMutex;
    void* m_ffmpegProc = nullptr;
    void* m_ffmpegStdinWr = nullptr;
};
