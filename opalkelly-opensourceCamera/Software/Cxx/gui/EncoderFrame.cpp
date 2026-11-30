/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "EncoderFrame.h"

#include <algorithm>

using namespace okcli;

namespace {
wxString mb(double bytes) { return wxString::Format("%.1f", bytes / 1e6); }
}

EncoderFrame::EncoderFrame(wxWindow* parent, Sources sources)
    : wxFrame(parent, wxID_ANY, "Encoders", wxDefaultPosition, wxSize(740, 540), wxDEFAULT_FRAME_STYLE | wxFRAME_FLOAT_ON_PARENT),
      m_src(std::move(sources)), m_timer(this) {
    auto* root = new wxPanel(this);
    auto* col = new wxBoxSizer(wxVERTICAL);

    col->Add(new wxStaticText(root, wxID_ANY, "Audio: data waiting for the encoders"), 0, wxLEFT | wxRIGHT | wxTOP, 10);
    m_gauge = new wxGauge(root, wxID_ANY, 1000, wxDefaultPosition, wxSize(-1, 16));
    col->Add(m_gauge, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, 10);
    m_queueText = new wxStaticText(root, wxID_ANY, "no recording");
    col->Add(m_queueText, 0, wxLEFT | wxRIGHT | wxTOP, 10);

    m_list = new wxListCtrl(root, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL | wxLC_HRULES);
    m_list->InsertColumn(0, "FLAC encoder", wxLIST_FORMAT_LEFT, 170);
    m_list->InsertColumn(1, "State", wxLIST_FORMAT_LEFT, 80);
    m_list->InsertColumn(2, "PCM in (MB)", wxLIST_FORMAT_RIGHT, 90);
    m_list->InsertColumn(3, "File (MB)", wxLIST_FORMAT_RIGHT, 80);
    m_list->InsertColumn(4, "Size / PCM", wxLIST_FORMAT_RIGHT, 80);
    m_list->InsertColumn(5, "CPU", wxLIST_FORMAT_RIGHT, 60);
    m_list->InsertColumn(6, "Writer waiting", wxLIST_FORMAT_RIGHT, 100);
    col->Add(m_list, 1, wxEXPAND | wxALL, 10);

    m_videoText = new wxStaticText(root, wxID_ANY, "Video: no recording");
    col->Add(m_videoText, 0, wxLEFT | wxRIGHT, 10);
    auto* note = new wxStaticText(root, wxID_ANY,
        "The encoders are background ffmpeg processes (no window, low priority). 'Writer waiting' = share of the time the recorder had to wait for that\n"
        "encoder: near 100 % on every row means the encoders do not keep up; the recording stops with an error when the queue is full.");
    note->SetForegroundColour(wxColour(110, 110, 110));
    col->Add(note, 0, wxALL, 10);
    root->SetSizer(col);
    auto* top = new wxBoxSizer(wxVERTICAL);
    top->Add(root, 1, wxEXPAND);
    SetSizer(top);
    SetMinSize(wxSize(640, 380));

    Bind(wxEVT_TIMER, &EncoderFrame::OnTimer, this);
    Bind(wxEVT_SHOW, &EncoderFrame::OnShow, this);
    Bind(wxEVT_CLOSE_WINDOW, &EncoderFrame::OnCloseWindow, this);
    UpdateNow();
}

void EncoderFrame::OnTimer(wxTimerEvent&) { UpdateNow(); }
void EncoderFrame::OnShow(wxShowEvent& e) {
    if (e.IsShown()) { m_timer.Start(500); UpdateNow(); }
    else m_timer.Stop();
    e.Skip();
}
void EncoderFrame::OnCloseWindow(wxCloseEvent& e) {
    if (e.CanVeto()) { e.Veto(); Hide(); }                 // hidden, not destroyed: the encoding goes on
    else Destroy();
}

void EncoderFrame::UpdateNow() {
    // ---- audio
    AudioCapture::WriterStatus ws;
    if (m_src.audio) ws = m_src.audio();
    if (ws.queueLimit > 0) {
        const double pct = 100.0 * double(ws.queuedBytes) / double(ws.queueLimit);
        m_gauge->SetValue(std::min(1000, int(pct * 10)));
        m_queueText->SetLabel(wxString::Format("%s MB of %s MB (%.0f %%), %.2f s of audio%s", mb(double(ws.queuedBytes)), mb(double(ws.queueLimit)), pct, ws.queuedSeconds,
                                               pct > 50 ? "  - the encoders are falling behind" : ""));
        m_queueText->SetForegroundColour(pct > 50 ? wxColour(200, 60, 20) : wxColour(60, 60, 60));
    } else {
        m_gauge->SetValue(0);
        m_queueText->SetLabel(ws.encoders.empty() ? "no recording" : "recording stopped");
        m_queueText->SetForegroundColour(wxColour(60, 60, 60));
    }
    // rows: newest segment first
    long row = 0;
    std::map<std::string, Prev> now;
    for (auto it = ws.encoders.rbegin(); it != ws.encoders.rend(); ++it) {
        const EncoderMonitor::Snapshot sn = (*it)->snapshot();
        for (const EncoderRow& r : sn.rows) {
            const std::string key = sn.title + "/" + r.name;
            const Prev p = m_prev.count(key) ? m_prev[key] : Prev();
            const double dWall = r.elapsedMs - p.elapsed;
            wxString cpu = "-", wait = "-";
            if (r.cpuSeconds >= 0 && p.cpu >= 0 && dWall > 50) cpu = wxString::Format("%.0f %%", 100.0 * (r.cpuSeconds - p.cpu) * 1000.0 / dWall);
            if (dWall > 50 && r.state == "running") wait = wxString::Format("%.0f %%", 100.0 * (r.blockedMs - p.blocked) / dWall);
            now[key] = Prev{r.cpuSeconds, r.blockedMs, r.elapsedMs};
            const wxString name = wxString::FromUTF8(sn.title) + wxString::FromUTF8(" · ") + wxString::FromUTF8(r.name);
            const wxString ratio = r.bytesIn > 0 ? wxString::Format("%.0f %%", 100.0 * double(r.bytesOut) / double(r.bytesIn)) : wxString("-");
            if (row >= m_list->GetItemCount()) m_list->InsertItem(row, name);
            else m_list->SetItem(row, 0, name);
            m_list->SetItem(row, 1, wxString::FromUTF8(r.state));
            m_list->SetItem(row, 2, mb(double(r.bytesIn)));
            m_list->SetItem(row, 3, mb(double(r.bytesOut)));
            m_list->SetItem(row, 4, ratio);
            m_list->SetItem(row, 5, cpu);
            m_list->SetItem(row, 6, wait);
            m_list->SetItemTextColour(row, r.state == "error" ? wxColour(200, 40, 20) : (r.state == "done" ? wxColour(120, 120, 120) : wxColour(20, 20, 20)));
            row++;
        }
    }
    while (m_list->GetItemCount() > row) m_list->DeleteItem(m_list->GetItemCount() - 1);
    m_prev.swap(now);
    // ---- video
    VideoStats vs;
    if (m_src.video) vs = m_src.video();
    if (vs.armed || vs.framesWritten > 0) {
        wxString t = wxString::Format("Video (%s): %llu frames written", wxString::FromUTF8(vs.encoder), (unsigned long long)vs.framesWritten);
        if (vs.framesDropped) t += wxString::Format(", %llu dropped", (unsigned long long)vs.framesDropped);
        if (vs.framesHeld) t += wxString::Format(", %llu copies", (unsigned long long)vs.framesHeld);
        if (vs.queueLimit) t += wxString::Format(" - queue %s MB of %s MB", mb(double(vs.queuedBytes)), mb(double(vs.queueLimit)));
        if (!vs.error.empty()) t += "  - STOPPED: " + wxString::FromUTF8(vs.error);
        m_videoText->SetLabel(t);
    } else {
        m_videoText->SetLabel("Video: no recording");
    }
}
