/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// EncoderFrame.h — floating "Encoders" window: follows the background encoding of a recording.
//   * audio: the writer queue (audio waiting for the encoders, in MB, seconds and % of the limit) and one row per FLAC encoder
//     (8 per segment, the segments still being closed included): state, raw PCM in, file size, compression, CPU, waiting share;
//   * video: frames written / dropped / copied, queue fill.
// The encoders are separate ffmpeg processes (no console window, below-normal priority); "waiting" is the share of the time the writer
// had to wait for that encoder because its pipe was full: ~100 % on every row means the encoders do not keep up.
// No dependency on the FrontPanel SDK: it reads the data through two callbacks. All methods are for the GUI (main) thread.

#pragma once

#include <functional>
#include <map>
#include <string>

#include <wx/wx.h>
#include <wx/listctrl.h>

#include "AudioStream.h"
#include "VideoRecorder.h"

class EncoderFrame : public wxFrame {
public:
    struct Sources {
        std::function<okcli::AudioCapture::WriterStatus()> audio;      // may be empty
        std::function<okcli::VideoStats()> video;                      // may be empty
    };
    EncoderFrame(wxWindow* parent, Sources sources);

    void UpdateNow();                                                   // one refresh (also called by the 2 Hz timer while visible)
    wxListCtrl* List() { return m_list; }                               // for tests
    wxString QueueText() const { return m_queueText->GetLabel(); }
    wxString VideoText() const { return m_videoText->GetLabel(); }

private:
    void OnTimer(wxTimerEvent&);
    void OnShow(wxShowEvent&);
    void OnCloseWindow(wxCloseEvent&);

    Sources m_src;
    wxStaticText* m_queueText = nullptr;
    wxGauge* m_gauge = nullptr;
    wxListCtrl* m_list = nullptr;
    wxStaticText* m_videoText = nullptr;
    wxTimer m_timer;
    struct Prev { double cpu = -1, blocked = 0, elapsed = 0; };
    std::map<std::string, Prev> m_prev;                                 // per encoder: values of the previous refresh (rates)
};
