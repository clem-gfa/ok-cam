/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// main_gui.cpp — wxWidgets camera GUI driving the camera backend (GuiCameraBackend).
//
// THREADING/QUEUING uses a joinable wxThread (closures
// in a wxMessageQueue; empty action = quit; block Receive idle / ReceiveTimeout(0) streaming +
// capture on timeout; try/catch+MISC_ERROR; ONE wxEVT_THREAD event + Result-enum discriminant +
// device-id payload + late-event filtering; single lock-free image buffer; memcpy+Refresh in the
// handler + render in OnPaint; ClearCameraThreadQueue+Quit+Unbind+Wait shutdown; IsMain/
// CheckCalledInCameraThread asserts).
//
// DEVICE ENUMERATION uses a FrontPanelManager monitor
// (separate thread) calls OnDeviceAdded/OnDeviceRemoved (marshaled to the GUI thread via CallAfter,
// with the same pending-until-StartDeviceProcessing handshake); the GUI probes each added device
// for its identity. (Hot-plug add/remove updates the device list live.)

#include <wx/wx.h>
#include <wx/bmpbndl.h>
#include <wx/config.h>
#include <wx/dcbuffer.h>
#include <wx/filename.h>
#include <wx/msgqueue.h>
#include <wx/scrolwin.h>
#include <wx/spinctrl.h>
#include <wx/statline.h>
#include <wx/stdpaths.h>
#include <wx/tglbtn.h>
#include <wx/xrc/xmlres.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <deque>
#include <functional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "AcousticCamera.h"
#include "AudioFrame.h"
#include "EncoderFrame.h"
#include "GuiCameraBackend.h"
#include "RgbViewport.h"
#include "ObjectDetector.h"
#include "UserIoFrame.h"
#include "VideoRecorder.h"
#ifdef OKCAM_WITH_ONNX
#include "OnnxYoloDetector.h"
#endif
#include "okFrontPanel.h"

using okcli::GuiCameraBackend;

// Device capabilities passed to the GUI on SetupGood, so it can build the mode/size selectors
// (supported test modes + frame configurations, read from the camera control after open).
struct DeviceCaps {
    wxString name;
    bool tpgOnly = false;
    std::vector<int> testModes;                       // TestMode enum values
    std::vector<std::pair<int, int>> frameSizes;      // (columnCount, rowCount)
    okcli::CameraMode mode = okcli::CameraMode::Tpg;  // drives the exposure control's presentation
};

// How the exposure control should present itself. The number the GUI sends means different
// things per sensor — see CameraTypes.h: the AR0330 takes an exposure duration in milliseconds
// (a real integration time), while the OV5640 takes an AEC luminance target in 0..247 (a
// unitless brightness setpoint). A single label cannot honestly describe both, so the label and
// the readout follow the camera that is actually attached.
enum class ExposureUi {
    ShutterSpeed,  // AR0330: the stops are genuine shutter speeds, shown as 1/x
    AecTarget,     // OV5640: the value is a brightness setpoint, shown as its raw 0..247
    None           // no sensor (TPG); the control is disabled anyway
};

inline ExposureUi exposureUiFor(okcli::CameraMode m) {
    switch (m) {
        case okcli::CameraMode::SzgCam: return ExposureUi::ShutterSpeed;
        case okcli::CameraMode::Pcam:   return ExposureUi::AecTarget;
        case okcli::CameraMode::Imx219: return ExposureUi::ShutterSpeed;  // exposure time in ms, like the AR0330
        case okcli::CameraMode::Tpg:    return ExposureUi::None;
    }
    return ExposureUi::None;
}

// Group-label text for each presentation.
inline const char* exposureTitleFor(ExposureUi ui) {
    switch (ui) {
        case ExposureUi::ShutterSpeed: return "Exposure (1/s)";
        case ExposureUi::AecTarget:    return "Brightness (AEC target)";
        case ExposureUi::None:         return "Exposure";
    }
    return "Exposure";
}

// ============================================================================================
// FPManager — FrontPanel device hot-plug monitor.
// ============================================================================================
class FPManager : public OpalKelly::FrontPanelManager {
public:
    using Notify = std::function<void(const std::string& serial, bool added)>;

    FPManager(wxEvtHandler* sink, Notify cb, const std::string& realm)
        : OpalKelly::FrontPanelManager(realm), m_sink(sink), m_cb(std::move(cb)) {}

    // Flush devices detected before processing started, and let future ones through.
    void StartDeviceProcessing() {  // GUI thread
        m_started = true;
        for (const auto& s : m_pending) m_cb(s, true);
        m_pending.clear();
    }

    // FrontPanelManager callbacks — may arrive on the monitor thread; marshal to the GUI thread so
    // m_pending/m_started/m_cb are only ever touched there (single-thread access).
    void OnDeviceAdded(const char* serial) override { dispatch(serial, true); }
    void OnDeviceRemoved(const char* serial) override { dispatch(serial, false); }

private:
    void dispatch(const std::string& serial, bool added) {
        auto run = [this, serial, added]() {  // runs on the GUI thread
            if (m_started) m_cb(serial, added);
            else if (added) m_pending.insert(serial);
            else m_pending.erase(serial);
        };
        if (wxIsMainThread()) run();
        else m_sink->CallAfter(run);
    }

    wxEvtHandler* m_sink;
    Notify m_cb;
    bool m_started = false;
    std::set<std::string> m_pending;
};

// Worker -> GUI payloads for the microphones and the board user I/O (XEM8310 / DARWIN).
struct AudioStateEvent {
    bool running = false;
    std::shared_ptr<okcli::AudioCapture> audio;   // shared: the GUI reads stats/peaks and starts/stops recordings on it
    std::string message;
};
struct UserIoEvent {
    bool present = false;
    uint32_t leds = 0, buttons = 0;
    std::string message;
};

// ============================================================================================
// CameraWorker — runs camera operations on a dedicated thread (no enumeration; that's FPManager's job).
// ============================================================================================
class CameraWorker : public wxThread {
public:
    enum Result { SetupGood, SetupFail, CaptureGood, CaptureFail, CaptureShort, CaptureTimeout, Error,
                  DeviceProbed, AudioState, AudioCounters, UserIoPresence, UserIoState };
    using Action = std::function<void()>;

    // Opens a device by serial through the FrontPanelManager (the single open authority).
    using Opener = std::function<OpalKelly::FrontPanelPtr(const std::string&)>;

    CameraWorker(wxEvtHandler* sink, std::string bitfilesRoot, Opener opener)
        : wxThread(wxTHREAD_JOINABLE), m_sink(sink), m_bitfilesRoot(std::move(bitfilesRoot)),
          m_opener(std::move(opener)) {
        m_frame.rgb.reserve(static_cast<std::size_t>(2304) * 1296 * 3);  // fixed buffer, no realloc
    }

    void CallInCameraThread(Action a) {
        if (!IsMain()) throw std::runtime_error("Requests must be posted from the main thread.");
        m_requests.Post(std::move(a));
    }
    void Quit() {
        if (!IsMain()) throw std::runtime_error("Quit() must be called from the main thread.");
        m_requests.Post(Action());
    }
    void ClearCameraThreadQueue() { m_requests.Clear(); }

    // Probe a newly-detected device on the worker thread, so EVERY manager Open (probe + connect)
    // is serialized on one thread — the probe handle is fully closed before connect re-opens it.
    void RequestProbe(std::string serial) {
        CallInCameraThread([this, serial]() {
            CheckCalledInCameraThread();
            OpalKelly::FrontPanelPtr fp = m_opener(serial);
            GuiCameraBackend::DeviceEntry e;
            if (!fp || !GuiCameraBackend::describe(*fp, serial, e)) return;
            auto* ev = new wxThreadEvent;
            ev->SetInt(DeviceProbed);
            ev->SetPayload(e);
            wxQueueEvent(m_sink, ev);
        });
    }
    void RequestConnect(std::string serial, std::string realm, double exposure) {
        CallInCameraThread([this, serial, realm, exposure]() { Connect(serial, realm, exposure); });
    }
    void RequestSingleCapture() {
        CallInCameraThread([this]() { m_continuous = false; DoSingleCapture(); });
    }
    void RequestStartCapture() {
        CallInCameraThread([this]() { m_continuous = true; DoBufferedCapture(); });
    }
    void RequestStopCapture() { CallInCameraThread([this]() { m_continuous = false; }); }
    void RequestDisconnect() {
        CallInCameraThread([this]() { m_continuous = false; m_video.stop(); m_cam.close(); m_serial.clear(); PostAudioState(false, nullptr, ""); });
    }

    // ---- microphones (all run on this thread: the audio is serviced from it, see Entry()) -----------------------------
    void RequestAudioStart() {
        CallInCameraThread([this]() {
            CheckCalledInCameraThread();
            std::string err;
            if (m_cam.audioStart(err)) PostAudioState(true, m_cam.audio(), "");
            else PostAudioState(false, m_cam.audio(), err);
        });
    }
    void RequestAudioStop() {
        CallInCameraThread([this]() {
            CheckCalledInCameraThread();
            m_cam.audioStop();
            PostAudioState(false, m_cam.audio(), "");
        });
    }

    // ---- board user I/O (LEDs + buttons) -------------------------------------------------------------------------------
    void RequestUserIoProbe() {
        CallInCameraThread([this]() {
            CheckCalledInCameraThread();
            UserIoEvent st;
            try {
                okcli::UserIoDriver* io = m_cam.userIo();
                st.present = io && io->isPresent();
                if (!io) st.message = "this device has no user I/O";
            } catch (const std::exception& e) {
                st.message = std::string("presence check failed: ") + e.what();
            }
            PostUserIo(UserIoPresence, st);
        });
    }
    void RequestUserIoPoll() {
        CallInCameraThread([this]() {
            CheckCalledInCameraThread();
            UserIoEvent st;
            try {
                if (okcli::UserIoDriver* io = m_cam.userIo()) {
                    st.present = true;
                    st.leds = io->leds();
                    st.buttons = io->buttonsPressed();
                    PostUserIo(UserIoState, st);
                }
            } catch (const std::exception& e) {
                PostError(wxString("user I/O: ") + e.what());
            }
        });
    }
    void RequestSetLed(uint32_t led, bool on) {
        CallInCameraThread([this, led, on]() {
            CheckCalledInCameraThread();
            try {
                if (okcli::UserIoDriver* io = m_cam.userIo()) io->setLed(led, on);
            } catch (const std::exception& e) {
                PostError(wxString("user I/O: ") + e.what());
            }
        });
    }
    void RequestSetExposure(double e) {
        CallInCameraThread([this, e]() { CheckCalledInCameraThread(); std::string err; m_cam.setExposure(e, err); });
    }
    void RequestSetGains(int r, int g, int b) {
        CallInCameraThread([this, r, g, b]() { CheckCalledInCameraThread(); std::string err; m_cam.setGains(r, g, b, err); });
    }
    void RequestSetAWB(int v) {
        CallInCameraThread([this, v]() { CheckCalledInCameraThread(); std::string err; m_cam.setAWB(v, err); });
    }
    void RequestSetMotionSpeed(int v) {
        CallInCameraThread([this, v]() { CheckCalledInCameraThread(); std::string err; m_cam.setMotionSpeed(v, err); });
    }
    void RequestSetCameraMode(int testMode) {
        CallInCameraThread([this, testMode]() { CheckCalledInCameraThread(); std::string err; m_cam.setCameraMode(testMode, err); });
    }
    void RequestSetResolution(int index) {
        CallInCameraThread([this, index]() {
            CheckCalledInCameraThread();
            std::string err;
            if (!m_cam.setResolution(index, err)) PostError("resolution: " + err);
        });
    }
    void RequestRestart(double exp, int r, int g, int b, int awb, int testMode) {
        CallInCameraThread([this, exp, r, g, b, awb, testMode]() {
            CheckCalledInCameraThread();
            const bool wasContinuous = m_continuous;
            m_continuous = false;
            std::string err;
            if (!m_cam.restart(exp, r, g, b, awb, testMode, err)) { PostResult(SetupFail, err); return; }
            m_cam.warmup(2500, err);
            if (wasContinuous) { m_continuous = true; DoBufferedCapture(); }
        });
    }
    void RequestPipelineReset() {
        CallInCameraThread([this]() {
            CheckCalledInCameraThread();
            std::string err;
            if (!m_cam.resetPipeline(err)) PostError("pipeline reset: " + err);
        });
    }

    const GuiCameraBackend::Frame& CurrentFrame() const { return m_frame; }
    // Video recording (see VideoRecorder.h): frames are handed over from this thread, the GUI arms/stops it (thread-safe).
    okcli::VideoRecorder& Video() { return m_video; }

protected:
    ExitCode Entry() override {
        for (;;) {
            Action action;
            wxMessageQueueError rc;
            if (m_continuous || m_cam.audioRunning()) rc = m_requests.ReceiveTimeout(0, action);
            else rc = m_requests.Receive(action);
            switch (rc) {
                case wxMSGQUEUE_NO_ERROR:
                    if (!action) { m_cam.close(); return nullptr; }  // empty action = exit
                    try { action(); } catch (const std::exception& e) { PostError(e.what()); }
                    break;
                case wxMSGQUEUE_TIMEOUT:
                    if (m_cam.audioRunning()) ServiceAudio();
                    if (m_continuous) DoBufferedCapture();   // also services the audio between slices of each frame
                    break;
                case wxMSGQUEUE_MISC_ERROR: PostError("Failed to read message"); break;
            }
        }
    }

    void Connect(const std::string& serial, const std::string& realm, double exposure) {
        CheckCalledInCameraThread();
        (void)realm;  // the FrontPanelManager (the opener) already binds the realm
        m_continuous = false;
        m_video.stop();
        m_cam.close();  // release any previously-open device so a switch/re-open of one succeeds
        PostAudioState(false, nullptr, "");
        m_serial = serial;
        std::string err;
        OpalKelly::FrontPanelPtr fp = m_opener(serial);
        if (!fp) { PostResult(SetupFail, "could not open device " + serial); return; }
        // open() configures the FPGA and settles the hardware; startPipeline() brings up the sensor.
        if (!m_cam.open(std::move(fp), m_bitfilesRoot, "", err)) { PostResult(SetupFail, err); return; }
        // AWB gray-world threshold (0..255 = saturation threshold 0..1): 255 = use all pixels =
        // fully on, 0 = off. Default fully on so the FPGA white-balances the feed on every camera.
        if (!m_cam.startPipeline(exposure, 127, 127, 127, 255, -1, err)) { m_cam.close(); PostResult(SetupFail, err); return; }
        m_cam.warmup(2500, err);
        // SetupGood carries the device capabilities (payload), so the GUI can build the selectors.
        DeviceCaps caps;
        caps.name = m_cam.info().productName + " (" + okcli::cameraModeFriendly(m_cam.info().mode) + ")";
        caps.tpgOnly = m_cam.isTpgOnly();
        caps.mode = m_cam.info().mode;
        for (auto tm : m_cam.supportedTestModes()) caps.testModes.push_back(static_cast<int>(tm));
        for (const auto& fc : m_cam.supportedFrameConfigurations())
            caps.frameSizes.emplace_back(fc.dimensions.columnCount, fc.dimensions.rowCount);
        auto* e = new wxThreadEvent;
        e->SetInt(SetupGood);
        e->SetPayload(caps);
        wxQueueEvent(m_sink, e);
    }
    void DoSingleCapture() {
        CheckCalledInCameraThread();
        std::string err;
        if (m_cam.captureOnce(m_frame, err)) { RecordFrame(); wxQueueEvent(m_sink, NewEvent(CaptureGood)); }
        else PostResult(CaptureFail, err);
    }
    void DoBufferedCapture() {
        CheckCalledInCameraThread();
        std::string err;
        if (m_cam.captureFrame(m_frame, err)) {
            RecordFrame();
            auto* e = NewEvent(CaptureGood);
            e->SetExtraLong(0);  // missed-frame slot (the gateware exposes no count)
            wxQueueEvent(m_sink, e);
        } else { m_continuous = false; PostResult(CaptureFail, err); }
    }

private:
    // Hands the frame just captured to the video recorder (a copy into its queue: never waits for the disk / encoder), with
    // the FPGA timebase the audio side knows (so that the video can be aligned with the audio files).
    void RecordFrame() {
        if (!m_video.recording()) return;
        okcli::VideoSync sync;
        if (m_cam.audioRunning()) {
            if (auto a = m_cam.audio()) {
                const okcli::AudioStats st = a->stats();
                sync.valid = st.packets > 0;
                sync.audioTs = st.lastTs;
                sync.sofCount = st.lastVideoFrames;
                sync.sofTs = st.lastVideoTs;
                sync.audioSeq = st.lastSeq;
            }
        }
        m_video.writeFrame(m_frame.rgb.data(), m_frame.width, m_frame.height, sync);
    }

    // One service step of the microphones when no video transfer is running (the video transfers service them between
    // their slices), plus the FPGA counters about once a second for the status line.
    void ServiceAudio() {
        std::string err;
        if (!m_cam.audioPump(err)) {
            PostAudioState(false, m_cam.audio(), "microphones stopped: " + err);
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastCounters > std::chrono::seconds(1)) {
            m_lastCounters = now;
            okcli::MicCounters c;
            if (m_cam.audioCounters(c, err)) {
                auto* e = NewEvent(AudioCounters);
                e->SetPayload(c);
                wxQueueEvent(m_sink, e);
            }
        }
    }
    void PostAudioState(bool running, std::shared_ptr<okcli::AudioCapture> audio, const std::string& message) {
        AudioStateEvent st;
        st.running = running;
        st.audio = std::move(audio);
        st.message = message;
        auto* e = NewEvent(AudioState);
        e->SetPayload(st);
        wxQueueEvent(m_sink, e);
    }
    void PostUserIo(Result r, const UserIoEvent& st) {
        auto* e = NewEvent(r);
        e->SetPayload(st);
        wxQueueEvent(m_sink, e);
    }
    wxThreadEvent* NewEvent(Result r) const {
        auto* e = new wxThreadEvent;  // wxEVT_THREAD
        e->SetInt(r);
        e->SetPayload(m_serial);  // device-id tag
        return e;
    }
    void PostError(const wxString& msg) { auto* e = NewEvent(Error); e->SetString(msg); wxQueueEvent(m_sink, e); }
    void PostResult(Result r, const wxString& msg) { auto* e = NewEvent(r); e->SetString(msg); wxQueueEvent(m_sink, e); }
    void CheckCalledInCameraThread() const {
        if (wxThread::GetCurrentId() != GetId())
            throw std::runtime_error("Camera functions must be called in the camera thread.");
    }

    wxEvtHandler* m_sink;
    std::string m_bitfilesRoot;
    Opener m_opener;
    GuiCameraBackend m_cam;
    GuiCameraBackend::Frame m_frame;
    wxMessageQueue<Action> m_requests;
    bool m_continuous = false;
    std::string m_serial;
    std::chrono::steady_clock::time_point m_lastCounters{};
    okcli::VideoRecorder m_video;
};

// ============================================================================================
// HistogramPanel — RGB line histogram. Buffer is GBR order
// (channel 0 = Green, 1 = Blue, 2 = Red), 256 samples/channel.
// ============================================================================================
class HistogramPanel : public wxPanel {
public:
    explicit HistogramPanel(wxWindow* parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 170), wxFULL_REPAINT_ON_RESIZE) {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetBackgroundColour(wxColour(24, 24, 24));
        Bind(wxEVT_PAINT, &HistogramPanel::OnPaint, this);
    }
    void UpdateHistogram(const std::vector<uint32_t>& hist) {
        m_hist = hist;
        Refresh(false);
    }

private:
    void OnPaint(wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(wxColour(24, 24, 24)));
        dc.Clear();
        const wxSize sz = GetClientSize();
        if (sz.x <= 1 || sz.y <= 1) return;

        // Header strip: a "Histogram" title + an R/G/B legend, so the panel is clearly identifiable
        // (it's drawn even before the first frame, so an empty panel is still labelled).
        constexpr int kHeader = 22;
        wxFont font = GetFont();
        font.SetWeight(wxFONTWEIGHT_BOLD);
        dc.SetFont(font);
        dc.SetTextForeground(wxColour(205, 205, 205));
        dc.DrawText("Histogram", 10, 4);
        int lx = 10 + dc.GetTextExtent("Histogram").GetWidth() + 18;
        const struct { const char* t; wxColour c; } legend[3] = {
            {"R", wxColour(0xEB, 0x57, 0x57)}, {"G", wxColour(0x44, 0xBD, 0x84)},
            {"B", wxColour(0x3B, 0x62, 0xDA)}};
        for (const auto& L : legend) {
            dc.SetTextForeground(L.c);
            dc.DrawText(L.t, lx, 4);
            lx += dc.GetTextExtent(L.t).GetWidth() + 12;
        }
        dc.SetPen(wxPen(wxColour(48, 48, 48), 1));  // subtle separator under the header
        dc.DrawLine(0, kHeader, sz.x, kHeader);

        constexpr int N = 256;
        if (static_cast<int>(m_hist.size()) < 3 * N) return;
        const int base = sz.y - 1;
        const int span = sz.y - kHeader - 2;  // draw curves below the header strip
        if (span < 2) return;
        uint32_t mx = 1;
        for (uint32_t v : m_hist) mx = std::max(mx, v);
        const wxColour cols[3] = {wxColour(0x44, 0xBD, 0x84), wxColour(0x3B, 0x62, 0xDA),
                                  wxColour(0xEB, 0x57, 0x57)};  // G, B, R (GBR order)
        for (int ch = 0; ch < 3; ++ch) {
            dc.SetPen(wxPen(cols[ch], 1));
            int px = 0, py = base;
            for (int i = 0; i < N; ++i) {
                const int x = (i * (sz.x - 1)) / (N - 1);
                const int y = base - static_cast<int>(
                                  (static_cast<double>(m_hist[ch * N + i]) / mx) * span);
                if (i > 0) dc.DrawLine(px, py, x, y);
                px = x;
                py = y;
            }
        }
    }
    std::vector<uint32_t> m_hist;
};

// ============================================================================================
// CameraFrame — the main window.
// ============================================================================================

// Defined in embedded_assets.cpp (generated): the GUI resources (camera.xrc + logo/icon images) are
// compiled into the executable and registered in an in-memory filesystem, so the UI and branding load
// with no dependency on the on-disk assets/ folder.
bool           LoadEmbeddedCameraXrc();
wxBitmap       EmbeddedBitmap(const wxString& name);
wxBitmapBundle EmbeddedSVG(const wxString& name, const wxSize& size);
wxIcon         EmbeddedIcon(const wxString& name);

// Recording settings kept between runs (wxConfig "okcam-gui"): file prefix, last folder, ffmpeg location.
namespace recprefs {
inline std::string read(const char* key, const char* def = "") {
    wxConfig cfg("okcam-gui");
    return cfg.Read(key, def).ToStdString(wxConvUTF8);
}
inline void write(const char* key, const std::string& v) {
    wxConfig cfg("okcam-gui");
    cfg.Write(key, wxString::FromUTF8(v));
}
inline std::shared_ptr<okcli::RecordingSettings> load() {
    auto r = std::make_shared<okcli::RecordingSettings>();
    r->prefix = read("rec/prefix", "okcam");
    r->dir = read("rec/dir");
    r->audioDecimation = std::atoi(read("rec/adec", "1").c_str());
    r->audioBits = std::atoi(read("rec/abits", "24").c_str());
    if (!okcli::AudioRecordFormat{r->audioDecimation, r->audioBits}.valid()) { r->audioDecimation = 1; r->audioBits = 24; }
    r->audioFlac = read("rec/aflac", "0") == "1";
    r->ffmpegPath = read("rec/ffmpeg");
    return r;
}
}  // namespace recprefs

class CameraFrame : public wxFrame {
public:
    // false if the UI resources failed to load; OnInit then skips Show() instead of presenting a
    // half-built window (or dying silently with no message).
    bool m_uiOk = false;

    // Preferred window size, clamped to the display's work area (the usable screen excluding any
    // system bars). On a large display this gives the roomy 1440x1048 floating window; on a smaller
    // display it shrinks to fit so the title bar and all content stay on screen. It remains an
    // ordinary resizable window, never forced to maximize or fullscreen.
    static wxSize fitToDisplay(int w, int h) {
        const wxRect work = wxGetClientDisplayRect();
        return wxSize(wxMin(w, work.GetWidth()), wxMin(h, work.GetHeight()));
    }

    CameraFrame()
        : wxFrame(nullptr, wxID_ANY, "Camera Example Design (C++ / FrontPanel-Platform)",
                  wxDefaultPosition, fitToDisplay(1440, 1048)) {
        // Clamp the minimum too, so it can't force the window larger than the display.
        SetMinSize(fitToDisplay(1100, 848));
        Centre();
        const char* root = std::getenv("OKCAM_BITFILES");
        m_bitfilesRoot = (root && *root) ? std::string(root) : bitfilesDir().ToStdString();

        buildUi();
        if (!m_uiOk) return;  // UI resources failed to load (buildUi reported it); bail before wiring up
        Bind(wxEVT_THREAD, &CameraFrame::OnCameraThread, this);
        Bind(wxEVT_CLOSE_WINDOW, &CameraFrame::OnClose, this);

#ifdef __APPLE__
        // macOS: wxOSX only builds the application ("Apple") menu — which owns the standard
        // "Quit okCameraApp" item and its Cmd-Q key equivalent — when a wxMenuBar exists. This app
        // has no menus of its own, so without one Cmd-Q has nothing to fire and is silently inert.
        // An EMPTY menu bar is exactly enough: wxMenuBar::Init() creates the Apple menu itself, and
        // MacInstallMenuBar() hides only About/Preferences when the app doesn't supply them, leaving
        // Quit live. No visible menu titles are added. Guarded because an empty menu bar on
        // Windows/GTK renders as a blank menu strip across the top of the window.
        SetMenuBar(new wxMenuBar());
#endif
        // Route Quit through the normal close path so OnClose() runs the teardown (stopBusy +
        // stopRealm: worker joined, device closed, hot-plug monitor stopped). Without this, wx's
        // fallback handler calls wxApp::ExitMainLoop() directly and wxEVT_CLOSE_WINDOW never fires
        // (wxWidgets #18328) — Cmd-Q would appear to work while leaking the device handle and both
        // threads. Unguarded and cross-platform-safe: with no menu bar on Windows/Linux, no
        // wxID_EXIT command can ever be generated.
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { Close(true); }, wxID_EXIT);

        // Start on the local USB realm. The FrontPanel-over-IP button switches to a remote realm.
        startRealm("");
    }

private:
    // Create the FrontPanel monitor + worker for a realm ("" = local USB, "fpoip://..." = remote).
    // The FrontPanelManager is the single device-open authority; the worker opens through it.
    void startRealm(const std::string& realm) {
        m_realm = realm;
        m_fpManager = new FPManager(this,
            [this](const std::string& serial, bool added) {
                if (added) onDeviceAdded(serial); else onDeviceRemoved(serial); },
            m_realm);
        m_worker = new CameraWorker(this, m_bitfilesRoot,
            [this](const std::string& serial) {
                return OpalKelly::FrontPanelPtr(m_fpManager->Open(serial.c_str())); });
        m_worker->Run();
        try {
            m_fpManager->StartMonitoring();       // throws if the connection fails to come up (e.g. FPoIP)
            m_fpManager->StartDeviceProcessing();
        } catch (const std::exception& e) {
            // A transient connect failure (e.g. an FPoIP network hiccup at bring-up) must not crash the
            // app. Tear the half-started realm down and report it; for a remote realm, fall back to
            // local USB so the app stays alive and the user can retry.
            stopRealm();
            if (!realm.empty()) {
                m_realm.clear();
                m_realmText->SetLabel("Realm: Local USB");
                updateFpoipButton();
                setStatus(wxString::Format("FrontPanel-over-IP connection failed (%s) — back on Local USB.",
                                           e.what()));
                startRealm("");                   // local USB monitoring does not touch the network
            } else {
                setStatus(wxString::Format("Device monitoring failed to start: %s", e.what()));
            }
        }
    }

    // Tear down the worker (fully joined) FIRST, then the monitor — so the worker's opener can never
    // touch a deleted manager. Safe to call repeatedly.
    void stopRealm() {
        CameraWorker* w = m_worker;
        m_worker = nullptr;  // OnCameraThread guards on this
        if (w) { w->ClearCameraThreadQueue(); w->Quit(); w->Wait(); delete w; }
        if (m_fpManager) { m_fpManager->StopMonitoring(); delete m_fpManager; m_fpManager = nullptr; }
    }

    static wxString exeDir() {
        return wxFileName(wxStandardPaths::Get().GetExecutablePath()).GetPath();
    }

    // Where the staged data (camera_axi.lua, Bitfiles/) lives. On macOS the app is a .app bundle: the
    // executable is in Contents/MacOS and its data in Contents/Resources (Apple's layout, which also
    // lets the bundle code-sign cleanly). On Windows/Linux the data sits flat next to the executable.
    // This mirrors the staging split in gui/CMakeLists.txt.
    static wxString resourceDir() {
#ifdef __APPLE__
        return wxFileName(exeDir() + wxFILE_SEP_PATH + ".." + wxFILE_SEP_PATH + "Resources")
            .GetAbsolutePath();
#else
        return exeDir();
#endif
    }

    // Default bitfiles location: a "Bitfiles" folder in the resource dir (matches what the release
    // archive and the build both stage). OKCAM_BITFILES overrides this for custom-gateware builds.
    static wxString bitfilesDir() {
        return resourceDir() + wxFILE_SEP_PATH + "Bitfiles";
    }

    // The 36 discrete exposure stops. `label` is the shutter-speed DENOMINATOR and `value` is the
    // exposure in ms, so every stop satisfies value_ms == 1000 / denominator — the dial is a clean
    // 1/x sequence across its whole range.
    //
    // The last two stops used to be written "0\"3" and "0\"5" in photographic seconds notation
    // (0.3 s and 0.5 s). Those are exactly 1/3 s and 1/2 s, so they are now written as the
    // denominators 3 and 2 like every other stop. That makes the sequence uniform and lets the
    // readout render "1/x" for all 36 positions without special cases. The VALUES are unchanged —
    // this is purely notation, nothing different reaches the sensor.
    //
    // Default is index 24 ("30" → 33.3333 ms → displayed as 1/30).
    struct ExpStop { const char* label; double value; };
    static const std::vector<ExpStop>& exposureStops() {
        static const std::vector<ExpStop> s = {
            {"8000", 0.125}, {"6400", 0.15625}, {"5000", 0.2}, {"4000", 0.25}, {"3200", 0.3125},
            {"2500", 0.4}, {"2000", 0.5}, {"1600", 0.625}, {"1250", 0.8}, {"1000", 1}, {"800", 1.25},
            {"640", 1.5625}, {"500", 2}, {"400", 2.5}, {"320", 3.125}, {"250", 4}, {"200", 5},
            {"160", 6.25}, {"125", 8}, {"100", 10}, {"80", 12.5}, {"60", 16.6667}, {"50", 20},
            {"40", 25}, {"30", 33.3333}, {"25", 40}, {"20", 50}, {"15", 66.6667}, {"13", 76.9231},
            {"10", 100}, {"8", 125}, {"6", 166.6667}, {"5", 200}, {"4", 250}, {"3", 333.3333},
            {"2", 500}};
        return s;
    }
    static constexpr int kExposureDefaultIndex = 24;  // "30" → 1/30

    // Bind an XRC slider to update its value readout + invoke onChange.
    void wireSlider(wxSlider* s, wxStaticText* val, std::function<void(int)> onChange) {
        s->Bind(wxEVT_SLIDER, [s, val, onChange](wxCommandEvent&) {
            const int v = s->GetValue();
            if (val) val->SetLabel(wxString::Format("%d", v));
            onChange(v);
        });
    }

    // Branding header, built into the XRC placeholder (brand_host, 230 x 110): the CEA logo (assets/logo/cea.png,
    // replace that file to change it), the application name and an LED that lights while the camera captures.
    // The activity animation of the original lens logo is not used (m_busyBitmaps stays empty: startBusy() is a no-op).
    void buildBrand(wxWindow* host) {
        m_logoBitmap = EmbeddedBitmap("logo/cea.png");
        if (m_logoBitmap.IsOk()) {                      // fit in 96 x 64, keep the aspect ratio
            wxImage img = m_logoBitmap.ConvertToImage();
            const double k = std::min(96.0 / img.GetWidth(), 64.0 / img.GetHeight());
            if (k < 1.0) img.Rescale(int(img.GetWidth() * k), int(img.GetHeight() * k), wxIMAGE_QUALITY_HIGH);
            m_logoBitmap = wxBitmap(img);
        }
        const int logoH = m_logoBitmap.IsOk() ? m_logoBitmap.GetHeight() : 0;
        m_logoBmp = new wxStaticBitmap(host, wxID_ANY, m_logoBitmap.IsOk() ? m_logoBitmap : wxNullBitmap,
                                       wxPoint(0, std::max(0, (110 - logoH) / 2)));
        auto* name = new wxStaticText(host, wxID_ANY, "DARWIN", wxPoint(106, 34));
        wxFont f = name->GetFont();
        f.SetWeight(wxFONTWEIGHT_BOLD);
        f.SetPointSize(f.GetPointSize() + 3);
        name->SetFont(f);
        name->SetSize(name->GetTextExtent("DARWIN") + wxSize(6, 4));   // the best size was computed with the default font
        wxBitmap led = EmbeddedBitmap("logo/led.png");
        m_ledBmp = new wxStaticBitmap(host, wxID_ANY, led.IsOk() ? led : wxNullBitmap, wxPoint(106, 66));
        m_ledBmp->Hide();
        m_busyTimer = new wxTimer(this);
        Bind(wxEVT_TIMER, &CameraFrame::OnBusyTick, this, m_busyTimer->GetId());
    }

    void buildUi() {
        // The version belongs in the title because on Linux there is nowhere else for it: that
        // archive ships only this GUI, ELF binaries have no file-properties equivalent of the
        // macOS Info.plist or a Windows VERSIONINFO resource, and okcameracli is not shipped.
        SetTitle("CEA - DARWIN " OKCAM_VERSION);
        // Point the backend at camera_axi.lua (staged in the resource dir) for the server-side scripted
        // path over FPoIP. Only used when remote; local/TPG stay C++-direct. Env override wins.
        wxString luaEnv;
        if (!wxGetEnv("OKCAM_LUA", &luaEnv) || luaEnv.IsEmpty())
            wxSetEnv("OKCAM_LUA", resourceDir() + wxFILE_SEP_PATH + "camera_axi.lua");
#ifdef __WXMSW__
        { wxIcon ic = EmbeddedIcon("okApp.ico"); if (ic.IsOk()) SetIcon(ic); }
#endif
        // Load the sidebar/layout from the XRC. It is embedded in the executable (see embedded_xrc.cpp),
        // so the UI never depends on an external file - a missing or corrupt resource is the one failure
        // that would otherwise abort startup with no window and no message.
        wxXmlResource::Get()->InitAllHandlers();
        wxPanel* root = LoadEmbeddedCameraXrc()
                            ? wxXmlResource::Get()->LoadPanel(this, "root_panel")
                            : nullptr;
        if (!root) {
            wxMessageBox(
                "CEA - DARWIN could not load its user-interface resources and cannot start.\n"
                "The application files may be incomplete or corrupted. Reinstall from the original archive.",
                "CEA - DARWIN", wxOK | wxICON_ERROR);
            return;  // m_uiOk stays false; the constructor and OnInit both bail out cleanly
        }
        auto* frameSizer = new wxBoxSizer(wxVERTICAL);
        frameSizer->Add(root, 1, wxEXPAND);
        SetSizer(frameSizer);
        m_uiOk = true;

        // Bind the named XRC controls to our members.
        m_sidebar          = XRCCTRL(*this, "scrolled_sidebar", wxScrolledWindow);
        // Reserve room for the sidebar's vertical scrollbar. When the window is short enough that the
        // control column doesn't fit (e.g. on a smaller display), the sidebar scrolls vertically; a
        // gutter scrollbar would otherwise eat into the fixed sidebar width and clip the right edge of
        // the controls (the FPS readout, the choices, the sliders). Widen the sidebar by the
        // platform's scrollbar width so its content keeps the width the layout was designed for. On a
        // tall window no scrollbar appears, so this just leaves a few pixels of harmless extra width.
        {
            int sbw = wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, m_sidebar);
            if (sbw <= 0) sbw = m_sidebar->FromDIP(16);  // macOS overlay scrollbars report 0
            wxSize sb = m_sidebar->GetMinSize();
            int base = sb.GetWidth() > 0 ? sb.GetWidth() : m_sidebar->FromDIP(300);
            m_sidebar->SetMinSize(wxSize(base + sbw, sb.GetHeight()));
        }
        m_realmText        = XRCCTRL(*this, "text_realm", wxStaticText);
        m_fpoipBtn         = XRCCTRL(*this, "btn_fpoip", wxButton);
        m_deviceChoice     = XRCCTRL(*this, "choice_devices", wxChoice);
        m_status           = XRCCTRL(*this, "text_status", wxStaticText);
        m_panelCamera      = XRCCTRL(*this, "panel_camera", wxPanel);
        m_camFps           = XRCCTRL(*this, "text_camera_fps", wxStaticText);
        m_sysFps           = XRCCTRL(*this, "text_system_fps", wxStaticText);
        m_continuousBtn    = XRCCTRL(*this, "btn_continuous", wxToggleButton);
        m_captureBtn       = XRCCTRL(*this, "btn_capture", wxButton);
        m_pipelineResetBtn = XRCCTRL(*this, "btn_restart", wxButton);
        m_modeChoice       = XRCCTRL(*this, "choice_mode", wxChoice);
        m_motionPanel      = XRCCTRL(*this, "panel_motion", wxPanel);
        m_motionSlider     = XRCCTRL(*this, "slider_motion", wxSlider);
        m_motionVal        = XRCCTRL(*this, "val_motion", wxStaticText);
        m_sizeChoice       = XRCCTRL(*this, "choice_size", wxChoice);
        m_imageSizeChoice  = XRCCTRL(*this, "choice_imagesize", wxChoice);
        m_histChk          = XRCCTRL(*this, "chk_hist", wxCheckBox);
        m_exposureSlider   = XRCCTRL(*this, "slider_exposure", wxSlider);
        m_exposureLabel    = XRCCTRL(*this, "val_exposure", wxStaticText);
        m_exposureTitle    = XRCCTRL(*this, "lbl_exposure", wxStaticText);
        m_awbSlider        = XRCCTRL(*this, "slider_awb", wxSlider);
        m_awbVal           = XRCCTRL(*this, "val_awb", wxStaticText);
        m_rGainSlider      = XRCCTRL(*this, "slider_rgain", wxSlider);
        m_rGainVal         = XRCCTRL(*this, "val_rgain", wxStaticText);
        m_gGainSlider      = XRCCTRL(*this, "slider_ggain", wxSlider);
        m_gGainVal         = XRCCTRL(*this, "val_ggain", wxStaticText);
        m_bGainSlider      = XRCCTRL(*this, "slider_bgain", wxSlider);
        m_bGainVal         = XRCCTRL(*this, "val_bgain", wxStaticText);

        // Board tools (XEM8310 / DARWIN only, shown once such a device is connected): the 64 microphones and the user
        // LEDs / buttons. Appended at the end of the sidebar column that holds the image settings.
        {
            wxWindow* host = m_histChk->GetParent();
            wxSizer* column = m_histChk->GetContainingSizer();
            // Video recording (any camera): H.264 through ffmpeg when available, else raw RGB; with the microphones running the
            // audio is recorded with it (same session name), see VideoRecorder.h
            // Acoustic camera: beamforming of the 64 microphones, colour map laid over the image (not recorded in the video)
            m_acChk = new wxCheckBox(host, wxID_ANY, "Acoustic camera");
            m_acChk->SetToolTip("Delay-and-sum beamforming of the 64 microphones: where the sound comes from (microphones must be running)");
            m_acBand = new wxChoice(host, wxID_ANY);
            for (const char* b : {"2-6 kHz", "6-12 kHz", "8-20 kHz", "15-30 kHz", "30-45 kHz", "45-60 kHz"}) m_acBand->Append(b);
            m_acBand->SetSelection(2);
            m_acBand->SetToolTip("Frequency band analysed: use the highest band the source emits (a higher band gives a sharper map)");
            m_acRange = new wxChoice(host, wxID_ANY);
            for (const char* r : {"3 dB", "6 dB", "10 dB", "20 dB"}) m_acRange->Append(r);
            m_acRange->SetSelection(1);
            m_acRange->SetToolTip("Dynamic range of the colour map below the maximum");
            m_acFlipX = new wxCheckBox(host, wxID_ANY, "flip X");
            m_acFlipY = new wxCheckBox(host, wxID_ANY, "flip Y");
            m_acWide = new wxCheckBox(host, wxID_ANY, "wide field");
            m_acWide->SetToolTip("Map the whole front hemisphere around the camera image (the microphones hear much wider than the camera sees). "
                                 "The image is drawn small in the middle with a graticule in degrees. Beams get wider and ghost lobes more visible away from the axis.");
            m_acWideLimit = new wxChoice(host, wxID_ANY);
            for (const char* r : {"+-45 deg", "+-60 deg", "+-75 deg"}) m_acWideLimit->Append(r);
            m_acWideLimit->SetSelection(1);
            m_acWideLimit->SetToolTip("Horizontal limit of the wide map");
            m_acFlipX->SetToolTip("Tick if a source on the right of the image appears on the left");
            m_acFlipY->SetToolTip("Tick if a source at the top of the image appears at the bottom");
            m_acFov = new wxSpinCtrlDouble(host, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 20.0, 140.0, 62.2, 0.5);
            m_acFov->SetToolTip("Horizontal field of view of the camera in degrees (IMX219: 62.2)");
            m_acBaseBtn = new wxButton(host, wxID_ANY, "Baseline");
            m_acBaseBtn->SetToolTip("Measure the sound of the environment for ~2.5 s (only the usual noise: fans, ventilation...). Afterwards only what exceeds it is shown.");
            m_acBaseClear = new wxButton(host, wxID_ANY, "Clear");
            m_acSub = new wxCheckBox(host, wxID_ANY, "subtract");
            m_acSub->SetToolTip("Show only what exceeds the baseline (a blank map = nothing new)");
            m_acMargin = new wxChoice(host, wxID_ANY);
            for (const char* r : {"+1 dB", "+3 dB", "+6 dB"}) m_acMargin->Append(r);
            m_acMargin->SetSelection(1);
            m_acMargin->SetToolTip("A direction must exceed the baseline by this margin to appear: the higher, the fewer false alarms from fluctuating noise");
            m_acBaseBtn->Enable(false);
            m_acBaseClear->Enable(false);
            m_acSub->Enable(false);
            m_acMargin->Enable(false);
            m_acInfo = new wxStaticText(host, wxID_ANY, "");
            {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                row->Add(m_acChk, 1, wxALIGN_CENTRE_VERTICAL);
                row->Add(m_acBand, 0, wxALIGN_CENTRE_VERTICAL);
                column->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
                auto* row2 = new wxBoxSizer(wxHORIZONTAL);
                row2->Add(m_acRange, 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(6));
                row2->Add(m_acFov, 1, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(6));
                column->Add(row2, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(6));
                auto* row3 = new wxBoxSizer(wxHORIZONTAL);
                row3->Add(m_acFlipX, 0, wxRIGHT, FromDIP(10));
                row3->Add(m_acFlipY, 0, wxRIGHT, FromDIP(10));
                row3->Add(m_acWide, 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(6));
                row3->Add(m_acWideLimit, 0, wxALIGN_CENTRE_VERTICAL);
                column->Add(row3, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(6));
                auto* row4 = new wxBoxSizer(wxHORIZONTAL);
                row4->Add(m_acBaseBtn, 0, wxRIGHT, FromDIP(6));
                row4->Add(m_acBaseClear, 0, wxRIGHT, FromDIP(6));
                row4->Add(m_acSub, 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(6));
                row4->Add(m_acMargin, 0, wxALIGN_CENTRE_VERTICAL);
                column->Add(row4, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(6));
                column->Add(m_acInfo, 0, wxLEFT | wxRIGHT, FromDIP(16));
            }
            m_acBaseBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
                if (m_acoustic) { m_acoustic->captureBaseline(12); m_acSeq = 0; m_acWasCapturing = true; }
            });
            m_acBaseClear->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
                if (m_acoustic) { m_acoustic->clearBaseline(); m_acSub->SetValue(false); applyAcousticSubtract(); }
            });
            m_acSub->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { applyAcousticSubtract(); });
            m_acMargin->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { applyAcousticSubtract(); });
            m_acChk->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { setAcousticCamera(e.IsChecked()); });
            for (wxChoice* c : {m_acBand, m_acRange, m_acWideLimit}) c->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { applyAcousticSettings(); });
            for (wxCheckBox* c : {m_acFlipX, m_acFlipY, m_acWide}) c->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { applyAcousticSettings(); });
            m_acFov->Bind(wxEVT_SPINCTRLDOUBLE, [this](wxSpinDoubleEvent&) { applyAcousticSettings(); });
            // Object detection (YOLO26n, ONNX Runtime): boxes drawn over the image, not recorded in the video
            m_detectChk = new wxCheckBox(host, wxID_ANY, "Detect objects");
            m_detectInfo = new wxStaticText(host, wxID_ANY, "");
            m_detectRate = new wxChoice(host, wxID_ANY);
            for (const char* r : {"2 / s", "5 / s", "10 / s", "Max"}) m_detectRate->Append(r);
            m_detectRate->SetSelection(1);
            m_detectRate->SetToolTip("Analyses per second: the lower, the less CPU");
            {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                row->Add(m_detectChk, 1, wxALIGN_CENTRE_VERTICAL);
                row->Add(m_detectRate, 0, wxALIGN_CENTRE_VERTICAL);
                column->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            }
            m_detectRate->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { applyDetectionRate(); });
            column->Add(m_detectInfo, 0, wxLEFT | wxRIGHT, FromDIP(16));
#ifdef OKCAM_WITH_ONNX
            m_detectChk->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent& e) { setObjectDetection(e.IsChecked()); });
#else
            m_detectChk->Enable(false);
            m_detectRate->Enable(false);
            m_detectInfo->SetLabel("Not available: built without ONNX Runtime");
#endif
            m_recVideoLine = new wxStaticLine(host);
            m_recVideoBtn = new wxToggleButton(host, wxID_ANY, "Record video...");
            m_recVideoInfo = new wxStaticText(host, wxID_ANY, "");
            m_recVideoBtn->Enable(false);
            column->Add(m_recVideoLine, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                row->Add(new wxStaticText(host, wxID_ANY, "File name prefix"), 0, wxALIGN_CENTRE_VERTICAL | wxRIGHT, FromDIP(8));
                m_recPrefix = new wxTextCtrl(host, wxID_ANY, wxString::FromUTF8(m_recSettings->prefix));
                m_recPrefix->SetToolTip("Recordings are named <prefix>_<date>_<time>_video.* / _NNN.wav");
                row->Add(m_recPrefix, 1);
                column->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
                m_recPrefix->Bind(wxEVT_TEXT, [this](wxCommandEvent&) {
                    m_recSettings->setPrefix(m_recPrefix->GetValue().ToStdString(wxConvUTF8));
                });
                m_recSettings->listeners.push_back([this]() {
                    const wxString v = wxString::FromUTF8(m_recSettings->prefix);
                    if (m_recPrefix->GetValue() != v) m_recPrefix->ChangeValue(v);
                });
            }
            {   // size of the video files: x264 quality, picture size, frame rate (the audio format is in the Microphones window)
                auto* grid = new wxFlexGridSizer(2, FromDIP(6), FromDIP(8));
                grid->AddGrowableCol(1);
                auto addChoice = [&](const char* label, wxChoice*& ch, std::initializer_list<const char*> items, const char* tip, const char* key, int def) {
                    grid->Add(new wxStaticText(host, wxID_ANY, label), 0, wxALIGN_CENTRE_VERTICAL);
                    ch = new wxChoice(host, wxID_ANY);
                    for (const char* it : items) ch->Append(it);
                    ch->SetToolTip(tip);
                    const int i = std::atoi(recprefs::read(key, std::to_string(def).c_str()).c_str());
                    ch->SetSelection(i >= 0 && i < int(items.size()) ? i : def);
                    grid->Add(ch, 1, wxEXPAND);
                };
                addChoice("Video quality", m_vidQuality, {"High (large files)", "Standard", "Compact", "Small"},
                          "H.264 quality (CRF 18 / 23 / 28 / 33): lower quality = smaller files", "rec/vquality", 1);
                addChoice("Picture size", m_vidScale, {"100 %", "75 %", "50 %", "25 %"},
                          "Width and height of the recorded video, as a share of the camera's", "rec/vscale", 0);
                addChoice("Frame rate", m_vidRate, {"all frames", "1 of 2", "1 of 3", "1 of 6"},
                          "Record only one frame out of N", "rec/vrate", 0);
                // frame starts between the start of a frame and the moment the PC reads it: only shifts the timecode written in the mp4
                grid->Add(new wxStaticText(host, wxID_ANY, "Video delay"), 0, wxALIGN_CENTRE_VERTICAL);
                m_vidLatency = new wxSpinCtrl(host, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxSP_ARROW_KEYS, 0, 20,
                                              std::atoi(recprefs::read("rec/vlat", "0").c_str()));
                m_vidLatency->SetToolTip("Frames of latency between the start of a frame and the PC reading it. Calibrate once with a clap "
                                         "(align_audio_video.py --clap-frame ...) and enter it here: the timecode of the mp4 is then exact.");
                grid->Add(m_vidLatency, 1, wxEXPAND);
                column->Add(grid, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            }
            column->Add(m_recVideoBtn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            {
                auto* encBtn = new wxButton(host, wxID_ANY, "Encoders...");
                encBtn->SetToolTip("Follow the background encoders (video, FLAC audio): state, CPU, queue");
                encBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { showEncoderFrame(); });
                column->Add(encBtn, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(6));
            }
            column->Add(m_recVideoInfo, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            m_recVideoBtn->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) { toggleVideoRecording(e.IsChecked()); });
            m_recSettings->persist = [this]() { saveRecordingPrefs(); };
            okcli::prefetchFfmpegProbe(recprefs::read("rec/ffmpeg"));   // slow on Windows: done now, in the background, not when Record is pressed
            m_recTimer = new wxTimer(this);
            Bind(wxEVT_TIMER, [this](wxTimerEvent&) { updateVideoRecordingStatus(); }, m_recTimer->GetId());

            m_boardToolsLine = new wxStaticLine(host);
            m_audioBtn = new wxButton(host, wxID_ANY, "Microphones...");
            m_ioBtn = new wxButton(host, wxID_ANY, "User I/O...");
            auto* row = new wxBoxSizer(wxHORIZONTAL);
            row->Add(m_audioBtn, 1, wxRIGHT, FromDIP(6));
            row->Add(m_ioBtn, 1);
            column->Add(m_boardToolsLine, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
            column->Add(row, 0, wxEXPAND | wxALL, FromDIP(16));
            m_audioBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { showAudioFrame(); });
            m_ioBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { showUserIoFrame(); });
            showBoardTools(false);
        }

        // Long device labels must neither clip the controls nor be truncated (a wxChoice can't wrap).
        // Widen the fixed sidebar so the longest possible "board [peripheral]" (and the "Ready: ..."
        // status line) fits in full, measured in the control's own font + the dropdown arrow, padding and
        // scrollbar reserve. With the column sized to the widest label, the choices keep their natural
        // widths (no truncation of short ones like the Image Size "Scale"/"1:1"); the status/realm labels
        // ellipsize only as an edge-case safety (e.g. a very long FPoIP host), since the common strings fit.
        {
            const wxString widest = "Ready: SZG-HUB1450-AU10P (SZG-MIPI-8320)";  // longest board + peripheral
            const int need = m_deviceChoice->GetTextExtent(widest).GetWidth() + FromDIP(60);
            const wxSize sb = m_sidebar->GetMinSize();
            if (need > sb.GetWidth()) m_sidebar->SetMinSize(wxSize(need, sb.GetHeight()));
        }
        for (wxStaticText* t : {m_status, m_realmText}) {
            t->SetWindowStyleFlag(t->GetWindowStyleFlag() | wxST_ELLIPSIZE_END);
            t->SetMinSize(wxSize(FromDIP(60), -1));
        }

        // Fill the custom/animated placeholders (logo composite + image area) in code.
        buildBrand(XRCCTRL(*this, "brand_host", wxPanel));
        wxPanel* mainHost = XRCCTRL(*this, "main_host", wxPanel);
        auto* rightCol = new wxBoxSizer(wxVERTICAL);
        m_viewport = new RgbViewport(mainHost);
        rightCol->Add(m_viewport, 1, wxEXPAND);
        m_histPanel = new HistogramPanel(mainHost);
        rightCol->Add(m_histPanel, 0, wxEXPAND);
        mainHost->SetSizer(rightCol);
        m_histPanel->Show();  // histogram on by default (the "Show Histogram" box reflects it)

        m_continuousBtn->SetValue(true);
        m_histChk->SetValue(true);
        // Always enabled in local mode so a client with no local board can still start an FPoIP
        // connect; in remote mode it returns to local USB. Remote FPoIP support is checked on connect.
        m_fpoipBtn->Enable(true);

        // Wire handlers.
        m_deviceChoice->Bind(wxEVT_CHOICE, &CameraFrame::OnDeviceSelected, this);
        m_captureBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (m_ledBmp) m_ledBmp->Show();  // flash the LED for the single capture
            m_worker->RequestSingleCapture();
        });
        m_continuousBtn->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent&) { setContinuous(m_continuousBtn->GetValue()); });
        m_pipelineResetBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            m_worker->RequestRestart(exposureStops()[m_exposureSlider->GetValue()].value,
                                     m_rGainSlider->GetValue(), m_gGainSlider->GetValue(),
                                     m_bGainSlider->GetValue(), m_awbSlider->GetValue(), currentMode());
        });
        m_modeChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
            m_worker->RequestSetCameraMode(currentMode());
            updateMotionVisibility();
        });
        m_sizeChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
            const int sel = m_sizeChoice->GetSelection();
            if (sel >= 0)
                m_worker->RequestSetResolution(
                    static_cast<int>(reinterpret_cast<intptr_t>(m_sizeChoice->GetClientData(sel))));
        });
        m_imageSizeChoice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
            m_viewport->SetScaleToFit(m_imageSizeChoice->GetSelection() == 0);
        });
        m_histChk->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) {
            m_histPanel->Show(m_histChk->IsChecked());
            m_histPanel->GetParent()->Layout();
            m_viewport->Refresh();  // force a clean full repaint after the relayout
        });
        m_exposureSlider->Bind(wxEVT_SLIDER, [this](wxCommandEvent&) {
            const int i = m_exposureSlider->GetValue();
            m_exposureLabel->SetLabel(exposureReadout(i));
            m_worker->RequestSetExposure(exposureStops()[i].value);
        });
        // AWB slider value IS the gray-world saturation threshold written to the ISP register
        // (0..255 -> 0..1): 255 = all pixels used = fully on, 0 = off. No inversion.
        wireSlider(m_awbSlider, m_awbVal, [this](int v) { m_worker->RequestSetAWB(v); });
        wireSlider(m_rGainSlider, m_rGainVal, [this](int) { onGainChanged(); });
        wireSlider(m_gGainSlider, m_gGainVal, [this](int) { onGainChanged(); });
        wireSlider(m_bGainSlider, m_bGainVal, [this](int) { onGainChanged(); });
        wireSlider(m_motionSlider, m_motionVal, [this](int v) { m_worker->RequestSetMotionSpeed(v); });
        m_fpoipBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (!m_realm.empty()) { switchToRealm(""); return; }  // already remote → back to local USB
            const wxString realm = promptFpoip();
            if (!realm.IsEmpty()) switchToRealm(std::string(realm.utf8_str()));
        });
    }

    // Reflect the current realm on the FPoIP button (connect vs. return to local).
    void updateFpoipButton() {
        m_fpoipBtn->SetLabel(m_realm.empty() ? "FrontPanel-over-IP..." : "Back to Local USB");
    }

    void enableCameraControls(bool on) {
        if (m_recVideoBtn) m_recVideoBtn->Enable(on);
        m_panelCamera->Show(on);  // show/hide the whole control panel
        m_panelCamera->Layout();
        m_sidebar->FitInside();
        m_sidebar->Layout();
    }
    void setStatus(const wxString& s) { m_status->SetLabel(s); }

    // Continuous (video) on/off. Single Capture is disabled while continuous is on.
    // The LED lights while capturing.
    void setContinuous(bool on) {
        m_continuousBtn->SetValue(on);
        m_captureBtn->Enable(!on);
        if (m_ledBmp) m_ledBmp->Show(on);
        if (on) m_worker->RequestStartCapture();
        else m_worker->RequestStopCapture();
    }

    void startBusy() {
        if (m_busyBitmaps.empty() || !m_busyTimer) return;
        m_busyFrame = 0;
        m_busyTimer->Start(40);
    }
    void stopBusy() {
        if (m_busyTimer) m_busyTimer->Stop();
        if (m_logoBmp && m_logoBitmap.IsOk()) m_logoBmp->SetBitmap(m_logoBitmap);  // restore static logo
    }
    void OnBusyTick(wxTimerEvent&) {
        if (m_busyBitmaps.empty() || !m_logoBmp) return;
        m_busyFrame = (m_busyFrame + 1) % static_cast<int>(m_busyBitmaps.size());
        m_logoBmp->SetBitmap(m_busyBitmaps[m_busyFrame]);
    }

    void onGainChanged() {
        m_worker->RequestSetGains(m_rGainSlider->GetValue(), m_gGainSlider->GetValue(),
                                  m_bGainSlider->GetValue());
    }

    static wxString testModeLabel(int v) {
        switch (static_cast<okcli::TestMode>(v)) {
            case okcli::TestMode::HorizontalRamp: return "Horizontal Ramp";
            case okcli::TestMode::VerticalRamp: return "Vertical Ramp";
            case okcli::TestMode::TemporalRamp: return "Temporal Ramp";
            case okcli::TestMode::SolidRed: return "Solid Red";
            case okcli::TestMode::SolidGreen: return "Solid Green";
            case okcli::TestMode::SolidBlue: return "Solid Blue";
            case okcli::TestMode::SolidBlack: return "Solid Black";
            case okcli::TestMode::SolidWhite: return "Solid White";
            case okcli::TestMode::CombinedRamp: return "Combined Ramp";
            case okcli::TestMode::Pseudorandom: return "Pseudorandom";
            case okcli::TestMode::DPColorRamp: return "DP Color Ramp";
            case okcli::TestMode::DPBWVertical: return "DP B/W Vertical";
            case okcli::TestMode::DPColorSquare: return "DP Color Square";
        }
        return "Unknown";
    }

    void populateCameraMode(const DeviceCaps& caps) {
        m_modeChoice->Clear();
        if (!caps.tpgOnly)
            m_modeChoice->Append("Image Capture", reinterpret_cast<void*>(static_cast<intptr_t>(-1)));
        for (int tm : caps.testModes)
            m_modeChoice->Append(testModeLabel(tm), reinterpret_cast<void*>(static_cast<intptr_t>(tm)));
        if (m_modeChoice->GetCount() > 0) m_modeChoice->SetSelection(0);
        updateMotionVisibility();
    }

    // Motion Speed only applies to the moving ramp patterns (Horizontal/Vertical/Temporal ramp).
    void updateMotionVisibility() {
        const int m = currentMode();
        const bool show = (m == static_cast<int>(okcli::TestMode::HorizontalRamp) ||
                           m == static_cast<int>(okcli::TestMode::VerticalRamp) ||
                           m == static_cast<int>(okcli::TestMode::TemporalRamp));
        if (m_motionPanel && m_motionPanel->IsShown() != show) {
            m_motionPanel->Show(show);
            m_panelCamera->Layout();
            m_sidebar->FitInside();
            m_sidebar->Layout();
        }
    }

    // Render stop `i` the way the attached sensor actually interprets it.
    //
    //  ShutterSpeed (AR0330) — the value is a real integration time, so show the shutter speed
    //      as "1/x" using the stop's denominator label.
    //  AecTarget (OV5640) — the value is not a time at all; it is written to the AEC stable-range
    //      registers as a 0..247 luminance setpoint, clamped by PCAMCameraControl. Show the number
    //      that actually reaches the sensor, so the control does not claim a unit it does not have.
    //      Note this makes the clamping visible: the fastest stops all read 0 and the slowest all
    //      read 247, which is the pre-existing dead-zone defect tracked separately (R11.4) — this
    //      display change surfaces it rather than causing it.
    //  None (TPG) — no sensor; the control is disabled, so just show the raw stop.
    wxString exposureReadout(int i) const {
        const auto& stop = exposureStops()[i];
        switch (m_exposureUi) {
            case ExposureUi::ShutterSpeed:
                return wxString::Format("1/%s", stop.label);
            case ExposureUi::AecTarget:
                return wxString::Format("%d", std::max(0, std::min(247, static_cast<int>(stop.value))));
            case ExposureUi::None:
                break;
        }
        return wxString::Format("1/%s", stop.label);
    }

    // Point the exposure control at the sensor that is actually attached. Called on SetupGood.
    void applyExposureUi(okcli::CameraMode mode) {
        m_exposureUi = exposureUiFor(mode);
        if (m_exposureTitle) m_exposureTitle->SetLabel(exposureTitleFor(m_exposureUi));
        if (m_exposureLabel) m_exposureLabel->SetLabel(exposureReadout(m_exposureSlider->GetValue()));
        if (m_exposureTitle) m_exposureTitle->GetParent()->Layout();
    }

    void enableImageSettings(bool on) {  // disabled for TPG-only devices (no real sensor)
        m_exposureSlider->Enable(on);
        m_awbSlider->Enable(on);
        m_rGainSlider->Enable(on);
        m_gGainSlider->Enable(on);
        m_bGainSlider->Enable(on);
    }

    int currentMode() {  // selected Camera Mode (-1 = Image Capture), else a TestMode value
        const int sel = m_modeChoice->GetSelection();
        return (sel >= 0) ? static_cast<int>(reinterpret_cast<intptr_t>(m_modeChoice->GetClientData(sel)))
                          : -1;
    }

    void populateCaptureSize(const DeviceCaps& caps) {
        m_sizeChoice->Clear();
        for (std::size_t i = 0; i < caps.frameSizes.size(); ++i)
            m_sizeChoice->Append(
                wxString::Format("%dx%d", caps.frameSizes[i].first, caps.frameSizes[i].second),
                reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        if (m_sizeChoice->GetCount() > 0) m_sizeChoice->SetSelection(0);
    }

    // --- FrontPanelManager hot-plug callbacks (GUI thread) -----------------------------------
    void onDeviceAdded(const std::string& serial) {
        if (!m_worker) return;
        for (const auto& d : m_devices) if (d.serial == serial) return;  // already listed/queued
        m_worker->RequestProbe(serial);  // probe on the worker thread; result arrives as DeviceProbed
    }
    void onDeviceProbed(const GuiCameraBackend::DeviceEntry& e) {
        for (const auto& d : m_devices) if (d.serial == e.serial) return;  // de-dupe
        m_devices.push_back(e);
        rebuildDeviceChoice();
        if (!m_currentSerial.empty())  // a board arrived while another is active: list it, don't hijack
            setStatus(wxString::Format("%zu device(s) connected", m_devices.size()));
        makeDeviceActiveIfIdle(e.serial);  // connect the just-arrived device if idle (sets its own status)
    }
    void onDeviceRemoved(const std::string& serial) {
        for (std::size_t i = 0; i < m_devices.size(); ++i) {
            if (m_devices[i].serial == serial) { m_devices.erase(m_devices.begin() + i); break; }
        }
        if (serial == m_currentSerial) {  // the active device went away
            m_currentSerial.clear();
            m_worker->RequestDisconnect();
            enableCameraControls(false);
            m_viewport->ClearImage();
            m_deviceChoice->SetSelection(wxNOT_FOUND);
            setStatus("Camera connection lost");
        } else {
            setStatus(wxString::Format("Device %s disconnected", serial));
        }
        rebuildDeviceChoice();
    }

    void rebuildDeviceChoice() {
        const wxString keep = m_deviceChoice->GetStringSelection();
        m_deviceChoice->Clear();
        for (const auto& d : m_devices) {
            wxString label = d.productName;
            if (d.mode != okcli::CameraMode::Tpg)
                label += " [" + wxString(okcli::cameraModeFriendly(d.mode)) + "]";
            m_deviceChoice->Append(label);
        }
        if (!keep.empty()) m_deviceChoice->SetStringSelection(keep);
    }

    void OnDeviceSelected(wxCommandEvent&) {
        const int sel = m_deviceChoice->GetSelection();
        if (sel < 0 || sel >= static_cast<int>(m_devices.size())) return;
        connectDevice(m_devices[sel].serial);
    }

    // Select a device in the dropdown and bring it up. Shared by the manual dropdown handler and the
    // idle auto-connect (mirrors the RTL app's MakeDeviceActive/DoSelectDevice). The FPoIP button stays
    // enabled regardless, so a client with no local board can still reach FPoIP.
    void connectDevice(const std::string& serial) {
        int idx = -1;
        for (int i = 0; i < static_cast<int>(m_devices.size()); ++i)
            if (m_devices[i].serial == serial) { idx = i; break; }
        if (idx < 0) return;  // device went away before we could connect
        m_deviceChoice->SetSelection(idx);
        m_currentSerial = serial;  // events tagged for other devices are now filtered as "late"
        enableCameraControls(false);
        setStatus("Connecting to " + wxString(m_devices[idx].productName) + " ...");
        startBusy();
        m_worker->RequestConnect(serial, m_realm, exposureStops()[m_exposureSlider->GetValue()].value);
    }

    // Mirror the RTL app's MakeDeviceActiveIfNecessary: bring up a freshly-arrived device only when nothing
    // is currently active, so a reconnect auto-connects like the first plug-in while a second board never
    // hijacks an active one.
    void makeDeviceActiveIfIdle(const std::string& serial) {
        if (m_currentSerial.empty()) connectDevice(serial);
    }

    void OnCameraThread(wxThreadEvent& evt) {
        if (!m_worker) return;
        const int r = evt.GetInt();
        if (r == CameraWorker::DeviceProbed) {  // payload is a DeviceEntry, not a serial — handle first
            onDeviceProbed(evt.GetPayload<GuiCameraBackend::DeviceEntry>());
            return;
        }
        // Microphones / user I/O results carry their own payload types: handle them before the device filter.
        if (r == CameraWorker::AudioState) {
            const auto st = evt.GetPayload<AudioStateEvent>();
            if (m_audioFrame) m_audioFrame->OnAudioState(st.running, st.audio, wxString::FromUTF8(st.message));
            return;
        }
        if (r == CameraWorker::AudioCounters) {
            if (m_audioFrame) m_audioFrame->SetCounters(evt.GetPayload<okcli::MicCounters>());
            return;
        }
        if (r == CameraWorker::UserIoPresence) {
            const auto st = evt.GetPayload<UserIoEvent>();
            if (m_ioFrame) m_ioFrame->OnPresence(st.present, wxString::FromUTF8(st.message));
            return;
        }
        if (r == CameraWorker::UserIoState) {
            const auto st = evt.GetPayload<UserIoEvent>();
            if (m_ioFrame) m_ioFrame->OnState(st.leds, st.buttons);
            return;
        }
        if (r == CameraWorker::SetupGood) {  // not device-filtered
            stopBusy();
            const auto caps = evt.GetPayload<DeviceCaps>();
            setStatus("Ready: " + caps.name);
            populateCameraMode(caps);
            populateCaptureSize(caps);
            enableImageSettings(!caps.tpgOnly);
            applyExposureUi(caps.mode);
            showBoardTools(caps.mode == okcli::CameraMode::Imx219 && !caps.tpgOnly);
            enableCameraControls(true);
            // Every successful connect (first plug-in or a reconnect) starts in continuous/video, the
            // default view. An unplug's CaptureFail can leave the toggle off, so drive it on explicitly
            // via setContinuous() rather than trusting the toggle's current state.
            setContinuous(true);
            return;
        }
        // Late-event filter: ignore events tagged for a device we've switched away from.
        const std::string deviceId = evt.GetPayload<std::string>();
        if (deviceId != m_currentSerial) return;
        switch (r) {
            case CameraWorker::SetupFail:
                stopBusy();
                setStatus("Setup failed: " + evt.GetString());
                enableCameraControls(false);
                m_currentSerial.clear();
                break;
            case CameraWorker::CaptureGood: showFrame(); break;
            case CameraWorker::CaptureShort: setStatus("Capture readout short"); break;
            case CameraWorker::CaptureTimeout: setStatus("Capture timeout"); break;
            case CameraWorker::CaptureFail:
                setStatus("Capture failed: " + evt.GetString());
                m_continuousBtn->SetValue(false);
                m_captureBtn->Enable(true);
                break;
            case CameraWorker::Error: setStatus("Error: " + evt.GetString()); break;
        }
    }

    // ---- video (+ audio) recording ------------------------------------------------------------------------------------------
    // Saved when a recording starts (video or audio alone): prefix, folder, audio format, video size choices.
    void saveRecordingPrefs() {
        recprefs::write("rec/prefix", m_recSettings->prefix);
        recprefs::write("rec/dir", m_recSettings->dir);
        recprefs::write("rec/adec", std::to_string(m_recSettings->audioDecimation));
        recprefs::write("rec/abits", std::to_string(m_recSettings->audioBits));
        recprefs::write("rec/aflac", m_recSettings->audioFlac ? "1" : "0");
        if (m_vidQuality) recprefs::write("rec/vquality", std::to_string(m_vidQuality->GetSelection()));
        if (m_vidScale) recprefs::write("rec/vscale", std::to_string(m_vidScale->GetSelection()));
        if (m_vidRate) recprefs::write("rec/vrate", std::to_string(m_vidRate->GetSelection()));
        if (m_vidLatency) recprefs::write("rec/vlat", std::to_string(m_vidLatency->GetValue()));
    }
    void toggleVideoRecording(bool on) {
        if (!m_worker) { m_recVideoBtn->SetValue(false); return; }
        if (!on) { stopVideoRecording(); return; }
        wxDirDialog dlg(this, "Folder for the recordings", m_recSettings->dir.empty() ? wxGetHomeDir() : wxString::FromUTF8(m_recSettings->dir));
        if (dlg.ShowModal() != wxID_OK) { m_recVideoBtn->SetValue(false); return; }
        m_recSettings->setDir(dlg.GetPath().ToStdString(wxConvUTF8));
        // Prefix chosen by the user (sanitized for file names); the field shows what will really be used
        const std::string session = okcli::recordingSession(m_recSettings->prefix, false, std::time(nullptr));
        saveRecordingPrefs();
        okcli::VideoRecorderOptions opt;
        {   // size of the files (see the three choices of the sidebar); CRF 18 / 23 / 28 / 33, veryfast: much smaller than ultrafast for the same quality
            static const int kCrf[] = {18, 23, 28, 33}, kScale[] = {100, 75, 50, 25}, kDiv[] = {1, 2, 3, 6};
            auto at = [](wxChoice* c) { const int i = c ? c->GetSelection() : 0; return (i >= 0 && i < 4) ? i : 0; };
            opt.crf = kCrf[at(m_vidQuality)];
            opt.x264Preset = "veryfast";
            opt.scalePercent = kScale[at(m_vidScale)];
            opt.frameDivider = kDiv[at(m_vidRate)];
            opt.latencyFrames = m_vidLatency ? m_vidLatency->GetValue() : 0;
        }
        opt.ffmpegPath = recprefs::read("rec/ffmpeg");     // chosen earlier by the user; empty: PATH / usual install folders
        if (const char* c = std::getenv("OKCAM_VIDEO_CODEC")) opt.codec = c;     // auto | h264 | mjpeg | ffv1 | raw
        std::string why;
        bool started = m_worker->Video().start(m_recSettings->dir, session, opt, why);
        if (!started && why.rfind("ffmpeg not found", 0) == 0) {
            // Let the user point at ffmpeg once; remembered for next time
            wxMessageBox(wxString::FromUTF8(why) + "\n\nSelect ffmpeg(.exe) now?", "Video encoder missing", wxOK | wxICON_WARNING, this);
            wxFileDialog fd(this, "Locate ffmpeg", "", "", "ffmpeg|ffmpeg*|All files|*", wxFD_OPEN | wxFD_FILE_MUST_EXIST);
            if (fd.ShowModal() == wxID_OK) {
                opt.ffmpegPath = fd.GetPath().ToStdString(wxConvUTF8);
                started = m_worker->Video().start(m_recSettings->dir, session, opt, why);
                if (started) { recprefs::write("rec/ffmpeg", opt.ffmpegPath); m_recSettings->ffmpegPath = opt.ffmpegPath; }
            }
        }
        if (!started ||
            !okcli::videoDiskSpaceOk(m_recSettings->dir, m_worker->Video().codec(), why)) {
            m_worker->Video().stop();
            m_recVideoBtn->SetValue(false);
            m_recVideoInfo->SetLabel(wxString::FromUTF8(why));
            relayoutSidebar();
            return;
        }
        // With the microphones running, record the audio too (same folder + session name)
        wxString audioNote;
        if (m_audioFrame && m_audioFrame->IsRunning() && !m_audioFrame->IsRecording()) {
            std::string awhy;
            if (m_audioFrame->StartRecordingWith(m_recSettings->dir, session, awhy)) audioNote = " + audio";
            else audioNote = " (audio not recorded: " + wxString::FromUTF8(awhy) + ")";
        }
        m_recVideoNote = audioNote;
        m_recVideoBtn->SetLabel("Stop recording");
        m_recTimer->Start(500);
        updateVideoRecordingStatus();
    }
    void stopVideoRecording() {
        if (m_recTimer) m_recTimer->Stop();
        if (m_worker) m_worker->Video().stop();                                   // waits until the file is complete
        if (m_audioFrame && m_audioFrame->IsRecording() && !m_recVideoNote.IsEmpty()) m_audioFrame->StopRecording();
        m_recVideoBtn->SetValue(false);
        m_recVideoBtn->SetLabel("Record video...");
        updateVideoRecordingStatus(true);
    }
    void updateVideoRecordingStatus(bool final = false) {
        if (!m_worker) return;
        const okcli::VideoStats st = m_worker->Video().stats();
        wxString t;
        if (!st.error.empty()) {
            t = "Video recording stopped: " + wxString::FromUTF8(st.error);
            if (m_recTimer) m_recTimer->Stop();
            m_recVideoBtn->SetValue(false);
            m_recVideoBtn->SetLabel("Record video...");
        } else if (st.armed || final) {
            t = wxString::Format("%s%s: %llu frames", final ? "Recorded" : "Recording", m_recVideoNote, (unsigned long long)st.framesWritten);
            if (st.framesDropped) t += wxString::Format(", %llu DROPPED (encoder/disk too slow)", (unsigned long long)st.framesDropped);
            if (st.framesHeld) t += wxString::Format(" (%llu copies keep the timing)", (unsigned long long)st.framesHeld);
            t += "\n" + wxString::FromUTF8(st.encoder);
            if (st.fps > 0) t += wxString::Format(" %.3f fps", st.fps);
            if (!st.timecode.empty()) t += "\nTimecode " + wxString::FromUTF8(st.timecode);
            if (!st.path.empty()) t += "\n" + wxFileName(wxString::FromUTF8(st.path)).GetFullName();
        }
        m_recVideoInfo->SetLabel(t);
        m_recVideoInfo->Wrap(m_sidebar->GetClientSize().GetWidth() - FromDIP(48));
        relayoutSidebar();
    }
    void relayoutSidebar() { if (m_sidebar) { m_sidebar->Layout(); m_sidebar->FitInside(); } }

    void showBoardTools(bool on) {
        if (m_boardToolsLine) m_boardToolsLine->Show(on);
        if (m_audioBtn) m_audioBtn->Show(on);
        if (m_ioBtn) m_ioBtn->Show(on);
        if (!on) {
            if (m_audioFrame) m_audioFrame->Hide();
            if (m_ioFrame) m_ioFrame->Hide();
        }
        if (m_sidebar) { m_sidebar->Layout(); m_sidebar->FitInside(); }
    }
    // The windows are created on first use and then only hidden/shown: closing the microphone window does not stop the
    // acquisition or a recording.
    void showAudioFrame() {
        if (!m_audioFrame) {
            m_audioFrame = new AudioFrame(this, {
                [this]() { if (m_worker) m_worker->RequestAudioStart(); },
                [this]() { if (m_worker) m_worker->RequestAudioStop(); },
                [this]() { showEncoderFrame(); }}, m_recSettings);
        }
        m_audioFrame->Show();
        m_audioFrame->Raise();
    }
    // The Encoders window: background FLAC / video encoders (state, CPU, queue). Reads the recorders through callbacks.
    void showEncoderFrame() {
        if (!m_encFrame) {
            EncoderFrame::Sources src;
            src.audio = [this]() {
                std::shared_ptr<okcli::AudioCapture> a = m_audioFrame ? m_audioFrame->Audio() : nullptr;
                return a ? a->writerStatus() : okcli::AudioCapture::WriterStatus();
            };
            src.video = [this]() { return m_worker ? m_worker->Video().stats() : okcli::VideoStats(); };
            m_encFrame = new EncoderFrame(this, std::move(src));
        }
        m_encFrame->Show();
        m_encFrame->Raise();
    }
    void showUserIoFrame() {
        if (!m_ioFrame) {
            m_ioFrame = new UserIoFrame(this, {
                [this]() { if (m_worker) m_worker->RequestUserIoProbe(); },
                [this]() { if (m_worker) m_worker->RequestUserIoPoll(); },
                [this](uint32_t led, bool on) { if (m_worker) m_worker->RequestSetLed(led, on); }});
        }
        m_ioFrame->Show();
        m_ioFrame->Raise();
    }

    // ---- acoustic camera (beamforming of the 64 microphones, see AcousticCamera.h) ----------------------------------------------
    okcli::AcousticSettings acousticSettings() const {
        static const double kBands[][2] = {{2000, 6000}, {6000, 12000}, {8000, 20000}, {15000, 30000}, {30000, 45000}, {45000, 60000}};
        okcli::AcousticSettings s;
        const int b = m_acBand ? m_acBand->GetSelection() : 2;
        s.fLo = kBands[(b >= 0 && b < 6) ? b : 2][0];
        s.fHi = kBands[(b >= 0 && b < 6) ? b : 2][1];
        s.hfovDeg = m_acFov ? m_acFov->GetValue() : 62.2;
        s.aspect = m_acAspect;
        s.flipX = m_acFlipX && m_acFlipX->GetValue();
        s.flipY = m_acFlipY && m_acFlipY->GetValue();
        if (m_acWide && m_acWide->GetValue()) {
            // wide field: the map spans `extent` times the tangent range of the image, up to the chosen horizontal limit, with a coarser
            // grid per degree (32 cells across the camera field instead of 48) to keep the computation light
            static const double kLimits[] = {45.0, 60.0, 75.0};
            const int l = m_acWideLimit ? m_acWideLimit->GetSelection() : 1;
            const double tx = std::tan(s.hfovDeg * 3.14159265358979 / 360.0);
            s.extent = std::max(1.0, std::tan(kLimits[(l >= 0 && l < 3) ? l : 1] * 3.14159265358979 / 180.0) / tx);
            s.gridW = std::max(32, std::min(160, int(std::lround(32 * s.extent))));
            s.gridH = std::max(18, std::min(90, int(std::lround(18 * s.extent))));
        }
        return s;
    }
    double acousticRangeDb() const {
        static const double kRanges[] = {3, 6, 10, 20};
        const int r = m_acRange ? m_acRange->GetSelection() : 1;
        return kRanges[(r >= 0 && r < 4) ? r : 1];
    }
    void applyAcousticSettings() {
        if (m_acoustic) m_acoustic->setSettings(acousticSettings());
        m_acSeq = 0;                       // redraw the current map with the new range
    }
    void applyAcousticSubtract() {
        static const double kMargins[] = {1.0, 3.0, 6.0};
        const int i = m_acMargin ? m_acMargin->GetSelection() : 1;
        if (m_acoustic) m_acoustic->setSubtract(m_acSub && m_acSub->GetValue(), kMargins[(i >= 0 && i < 3) ? i : 1]);
        m_acSeq = 0;
    }
    void setAcousticCamera(bool on) {
        m_acoustic.reset();
        m_acWasCapturing = false;
        for (wxControl* c : std::initializer_list<wxControl*>{m_acBaseBtn, m_acBaseClear, m_acSub, m_acMargin}) c->Enable(false);
        m_acSub->SetValue(false);
        m_acSeq = 0;
        m_viewport->ClearOverlay();
        m_acInfo->SetLabel("");
        if (on) {
            std::shared_ptr<okcli::AudioCapture> audio = (m_audioFrame && m_audioFrame->IsRunning()) ? m_audioFrame->Audio() : nullptr;
            if (!audio) {
                m_acChk->SetValue(false);
                m_acInfo->SetLabel("Start the microphones first (Microphones window).");
                m_acInfo->Wrap(FromDIP(260));
            } else {
                m_acoustic = std::make_unique<okcli::AcousticWorker>(audio);
                applyAcousticSettings();
                applyAcousticSubtract();
                m_acBaseBtn->Enable(true);
                m_acMargin->Enable(true);
                m_acInfo->SetLabel("Computing...");
            }
        }
        relayoutSidebar();
    }
    // Called with every displayed frame: shows the newest acoustic map over the image.
    void updateAcoustic() {
        if (!m_acoustic) return;
        if (!m_audioFrame || !m_audioFrame->IsRunning()) {        // microphones stopped: nothing more to show
            m_acChk->SetValue(false);
            setAcousticCamera(false);
            m_acInfo->SetLabel("Microphones stopped.");
            return;
        }
        // baseline state: measuring / ready / discarded
        const auto bs = m_acoustic->baselineState();
        if (bs.valid && m_acWasCapturing) {                      // just measured: show what exceeds it right away
            m_acWasCapturing = false;
            m_acSub->SetValue(true);
            applyAcousticSubtract();
        }
        m_acBaseClear->Enable(bs.valid || bs.capturing);
        m_acSub->Enable(bs.valid);
        m_acBaseBtn->Enable(!bs.capturing);
        if (bs.discarded && !bs.valid && m_acSub->GetValue()) { m_acSub->SetValue(false); applyAcousticSubtract(); }
        wxString base;
        if (bs.capturing) base = wxString::Format("Baseline: measuring %d/%d... ", bs.collected, bs.total);
        else if (bs.discarded) base = "Baseline discarded (a setting changed): measure it again. ";
        else if (bs.valid) base = m_acSub->GetValue() ? "Baseline subtracted. " : "Baseline measured. ";

        const okcli::AcousticMap m = m_acoustic->latest();
        if (m.sequence == 0) {
            const std::string st = m_acoustic->status();
            if (!st.empty()) { m_acInfo->SetLabel(wxString::FromUTF8(st)); m_acInfo->Wrap(FromDIP(260)); }
            return;
        }
        if (m.sequence == m_acSeq) return;
        m_acSeq = m.sequence;
        m_viewport->SetOverlay(okcli::colorizeMap(m, acousticRangeDb()), m.w, m.h, m.extent, m.hfovDeg);
        const double xn = (m.peakX + 0.5) / m.w * 2 - 1, yn = (m.peakY + 0.5) / m.h * 2 - 1;
        // the marker: with a baseline as soon as something exceeds it, otherwise when the maximum stands out of a diffuse sound
        const bool mark = m.baselineApplied ? !m.empty : m.contrastDb > 3.0f;
        wxString label = wxString::Format("%+.0f / %+.0f deg", m.azimuthDeg, m.elevationDeg);
        if (m.baselineApplied) label += wxString::Format("  %+.0f dB", m.snrDb);
        m_viewport->SetOverlayMarker(mark, xn, yn, label);
        if (m.baselineApplied && m.empty)
            m_acInfo->SetLabel(base + "Nothing above the baseline.");
        else if (m.baselineApplied)
            m_acInfo->SetLabel(base + wxString::Format("az %+.1f deg, el %+.1f deg | %+.0f dB over the baseline | %.0f ms", m.azimuthDeg, m.elevationDeg, m.snrDb, m.computeMs));
        else
            m_acInfo->SetLabel(base + wxString::Format("az %+.1f deg, el %+.1f deg | contrast %.0f dB | level %.0f dB | %.0f ms", m.azimuthDeg, m.elevationDeg,
                                                       m.contrastDb, m.levelDb, m.computeMs));
        m_acInfo->Wrap(FromDIP(260));
    }

    // ---- object detection -----------------------------------------------------------------------------------------------
    // Model: $OKCAM_YOLO_MODEL, else models/yolo26n_320.onnx next to the executable.
    static std::string yoloModelPath() {
        wxString env;
        if (wxGetEnv("OKCAM_YOLO_MODEL", &env) && !env.IsEmpty()) return env.ToStdString(wxConvUTF8);
        return (resourceDir() + wxFILE_SEP_PATH + "models" + wxFILE_SEP_PATH + "yolo26n_320.onnx").ToStdString(wxConvUTF8);
    }
    void setObjectDetection(bool on) {
        m_viewport->ClearDetections();
        m_detector.reset();
        m_detSeq = 0;
        m_detectInfo->SetLabel("");
#ifdef OKCAM_WITH_ONNX
        if (on) {
            try {
                m_detector = std::make_unique<okcli::DetectionWorker>(std::make_unique<okcli::OnnxYoloDetector>(yoloModelPath()));
                applyDetectionRate();
                m_detectInfo->SetLabel("Loading...");
            } catch (const std::exception& e) {
                m_detectChk->SetValue(false);
                m_detectInfo->SetLabel(wxString::FromUTF8(e.what()));
                m_detectInfo->Wrap(FromDIP(260));
            }
        }
#else
        (void)on;
#endif
        relayoutSidebar();
    }
    void applyDetectionRate() {
        static const double kRates[] = {2, 5, 10, 0};     // 0 = no limit
        const int i = m_detectRate ? m_detectRate->GetSelection() : 1;
        if (m_detector) m_detector->setMaxRate(kRates[(i >= 0 && i < 4) ? i : 1]);
    }
    // Called with every displayed frame: hands it to the detection thread when that is idle and shows its newest result.
    void updateDetection(const GuiCameraBackend::Frame& f) {
        if (!m_detector) return;
        m_detector->submit(f.rgb.data(), f.width, f.height);
        const std::string err = m_detector->error();
        if (!err.empty()) {
            m_detectInfo->SetLabel(wxString::FromUTF8(err));
            m_detectInfo->Wrap(FromDIP(260));
            m_detector.reset();
            m_detectChk->SetValue(false);
            m_viewport->ClearDetections();
            relayoutSidebar();
            return;
        }
        const okcli::DetectionResult r = m_detector->latest();
        if (r.sequence == m_detSeq) return;
        m_detSeq = r.sequence;
        m_viewport->SetDetections(r);
        m_detectInfo->SetLabel(wxString::Format("%zu object(s), %.0f ms", r.objects.size(), r.inferenceMs));
    }

    void showFrame() {
        const GuiCameraBackend::Frame& f = m_worker->CurrentFrame();
        m_viewport->UpdateImage(f.rgb.data(), f.width, f.height);
        if (f.width > 0 && f.height > 0 && std::fabs(m_acAspect - double(f.width) / f.height) > 1e-3) {
            m_acAspect = double(f.width) / f.height;                 // the vertical field of view follows the image shape
            applyAcousticSettings();
        }
        updateAcoustic();
        updateDetection(f);
        if (m_histPanel->IsShown()) m_histPanel->UpdateHistogram(f.histogram);
        if (m_ledBmp && !m_continuousBtn->GetValue()) m_ledBmp->Hide();  // single-capture LED flash done
        ++m_frameCount;

        // System FPS = host pull rate; Camera FPS = unique sensor frames (frame.changed). Both are
        // sliding-window averages over the last 20 samples.
        const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch()).count();
        auto fpsOf = [](std::deque<long long>& ts) -> int {
            if (ts.size() < 2) return 0;
            const double dt = static_cast<double>(ts.back() - ts.front()) / (ts.size() - 1);
            return dt > 0 ? static_cast<int>(std::lround(1000.0 / dt)) : 0;
        };
        m_sysTs.push_back(now);
        if (m_sysTs.size() > 20) m_sysTs.pop_front();
        m_sysFps->SetLabel(wxString::Format("System FPS: %d", fpsOf(m_sysTs)));
        if (f.changed) {
            m_camTs.push_back(now);
            if (m_camTs.size() > 20) m_camTs.pop_front();
            m_camFps->SetLabel(wxString::Format("Camera FPS: %d", fpsOf(m_camTs)));
        }
    }

    void OnClose(wxCloseEvent& e) {
        stopBusy();
        if (m_worker && m_worker->Video().recording()) stopVideoRecording();
        stopRealm();
        e.Skip();
    }

    // Prompt for FrontPanel-over-IP connection details; returns a "fpoip://user:pass@host:port"
    // realm, or empty if cancelled / no host given.
    wxString promptFpoip() {
        wxDialog dlg(this, wxID_ANY, "Connect via FrontPanel-over-IP");
        auto* top = new wxBoxSizer(wxVERTICAL);
        auto* grid = new wxFlexGridSizer(2, 8, 10);
        grid->AddGrowableCol(1, 1);
        auto row = [&](const wxString& label, const wxString& def, long style) {
            grid->Add(new wxStaticText(&dlg, wxID_ANY, label), 0, wxALIGN_CENTRE_VERTICAL);
            auto* tc = new wxTextCtrl(&dlg, wxID_ANY, def, wxDefaultPosition, wxSize(220, -1), style);
            grid->Add(tc, 1, wxEXPAND);
            return tc;
        };
        wxTextCtrl* host = row("Host", "", 0);
        wxTextCtrl* port = row("Port", "9999", 0);
        wxTextCtrl* user = row("Username", "", 0);
        wxTextCtrl* pass = row("Password", "", wxTE_PASSWORD);
        top->Add(grid, 0, wxEXPAND | wxALL, 14);
        top->Add(dlg.CreateButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 14);
        dlg.SetSizerAndFit(top);
        if (dlg.ShowModal() != wxID_OK || host->GetValue().IsEmpty()) return wxString();
        wxString realm = "fpoip://";
        if (!user->GetValue().IsEmpty()) {
            realm += user->GetValue();
            if (!pass->GetValue().IsEmpty()) realm += ":" + pass->GetValue();
            realm += "@";
        }
        realm += host->GetValue() + ":" + (port->GetValue().IsEmpty() ? "9999" : port->GetValue());
        return realm;
    }

    // Switch the active realm (local USB or FPoIP): tear the current one down and re-enumerate.
    void switchToRealm(const std::string& realm) {
        stopRealm();
        m_devices.clear();
        m_currentSerial.clear();
        m_deviceChoice->Clear();
        enableCameraControls(false);
        m_viewport->ClearImage();
        m_realmText->SetLabel("Realm: " + (realm.empty() ? wxString("Local USB") : wxString(realm)));
        setStatus(realm.empty() ? "Monitoring for devices..."
                                : wxString("Connecting to " + realm + " ..."));
        startRealm(realm);
        updateFpoipButton();
    }

    CameraWorker* m_worker = nullptr;
    FPManager* m_fpManager = nullptr;
    std::string m_realm;          // "" = local USB
    std::string m_bitfilesRoot;
    std::vector<GuiCameraBackend::DeviceEntry> m_devices;
    std::string m_currentSerial;
    wxScrolledWindow* m_sidebar = nullptr;
    wxPanel* m_panelCamera = nullptr;
    wxChoice* m_deviceChoice = nullptr;
    wxChoice* m_modeChoice = nullptr;
    wxChoice* m_sizeChoice = nullptr;
    wxChoice* m_imageSizeChoice = nullptr;
    wxCheckBox* m_histChk = nullptr;
    wxStaticLine* m_recVideoLine = nullptr;
    wxToggleButton* m_recVideoBtn = nullptr;
    wxStaticText* m_recVideoInfo = nullptr;
    wxTimer* m_recTimer = nullptr;
    wxString m_recVideoNote;
    // prefix + folder of the recordings, shared with the microphone window; restored from wxConfig
    std::shared_ptr<okcli::RecordingSettings> m_recSettings = recprefs::load();
    wxTextCtrl* m_recPrefix = nullptr;
    wxChoice *m_vidQuality = nullptr, *m_vidScale = nullptr, *m_vidRate = nullptr;
    wxSpinCtrl* m_vidLatency = nullptr;
    EncoderFrame* m_encFrame = nullptr;
    wxCheckBox* m_acChk = nullptr;
    wxChoice *m_acBand = nullptr, *m_acRange = nullptr;
    wxCheckBox *m_acFlipX = nullptr, *m_acFlipY = nullptr, *m_acWide = nullptr;
    wxChoice* m_acWideLimit = nullptr;
    wxSpinCtrlDouble* m_acFov = nullptr;
    wxStaticText* m_acInfo = nullptr;
    wxButton *m_acBaseBtn = nullptr, *m_acBaseClear = nullptr;
    wxCheckBox* m_acSub = nullptr;
    wxChoice* m_acMargin = nullptr;
    bool m_acWasCapturing = false;
    std::unique_ptr<okcli::AcousticWorker> m_acoustic;      // alive while "Acoustic camera" is ticked
    uint64_t m_acSeq = 0;
    double m_acAspect = 16.0 / 9.0;
    wxCheckBox* m_detectChk = nullptr;
    wxChoice* m_detectRate = nullptr;
    wxStaticText* m_detectInfo = nullptr;
    std::unique_ptr<okcli::DetectionWorker> m_detector;   // alive while "Detect objects" is ticked
    uint64_t m_detSeq = 0;
    wxStaticLine* m_boardToolsLine = nullptr;
    wxButton* m_audioBtn = nullptr;
    wxButton* m_ioBtn = nullptr;
    AudioFrame* m_audioFrame = nullptr;     // created on first use; child of this frame (destroyed with it)
    UserIoFrame* m_ioFrame = nullptr;
    HistogramPanel* m_histPanel = nullptr;
    wxButton* m_fpoipBtn = nullptr;
    wxButton* m_captureBtn = nullptr;
    wxButton* m_pipelineResetBtn = nullptr;
    wxToggleButton* m_continuousBtn = nullptr;
    wxSlider* m_exposureSlider = nullptr;
    wxStaticText* m_exposureLabel = nullptr;
    wxStaticText* m_exposureTitle = nullptr;   // group label; text follows the attached sensor
    ExposureUi m_exposureUi = ExposureUi::None;
    wxSlider* m_awbSlider = nullptr;
    wxStaticText* m_awbVal = nullptr;
    wxPanel* m_motionPanel = nullptr;
    wxSlider* m_motionSlider = nullptr;
    wxStaticText* m_motionVal = nullptr;
    wxSlider* m_rGainSlider = nullptr;
    wxStaticText* m_rGainVal = nullptr;
    wxSlider* m_gGainSlider = nullptr;
    wxStaticText* m_gGainVal = nullptr;
    wxSlider* m_bGainSlider = nullptr;
    wxStaticText* m_bGainVal = nullptr;
    wxStaticText* m_realmText = nullptr;
    wxStaticText* m_status = nullptr;
    wxStaticText* m_camFps = nullptr;
    wxStaticText* m_sysFps = nullptr;
    std::deque<long long> m_sysTs, m_camTs;
    RgbViewport* m_viewport = nullptr;
    wxStaticBitmap* m_logoBmp = nullptr;
    wxStaticBitmap* m_ledBmp = nullptr;
    wxBitmap m_logoBitmap;
    std::vector<wxBitmap> m_busyBitmaps;
    wxTimer* m_busyTimer = nullptr;
    int m_busyFrame = 0;
    int m_frameCount = 0;
};

class CameraGuiApp : public wxApp {
public:
    bool OnInit() override {
        wxInitAllImageHandlers();
        auto* frame = new CameraFrame();
        if (!frame->m_uiOk) { frame->Destroy(); return false; }
        frame->Show(true);
        return true;
    }
};

wxIMPLEMENT_APP(CameraGuiApp);
