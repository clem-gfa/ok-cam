/**
 * Copyright (c) 2026 Opal Kelly Incorporated
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// RgbViewport.cpp — see header. memcpy in UpdateImage, render in
// OnPaint.

#include "RgbViewport.h"

#include <wx/dcbuffer.h>

#include <algorithm>
#include <cstring>

namespace {
constexpr std::size_t kMaxRgb = static_cast<std::size_t>(2304) * 1296 * 3;  // largest frame (AR0330)
}

RgbViewport::RgbViewport(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxFULL_REPAINT_ON_RESIZE) {
    m_buf.reserve(kMaxRgb);  // fixed capacity — UpdateImage never reallocates
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetBackgroundColour(*wxBLACK);
    Bind(wxEVT_PAINT, &RgbViewport::OnPaint, this);
}

void RgbViewport::UpdateImage(const uint8_t* rgb, int width, int height) {
    if (!rgb || width <= 0 || height <= 0) return;
    const std::size_t n = static_cast<std::size_t>(width) * height * 3;
    if (n > kMaxRgb) return;
    m_buf.resize(n);                      // within reserved capacity → no reallocation
    std::memcpy(m_buf.data(), rgb, n);    // cheap copy out of the worker's lock-free buffer
    m_w = width;
    m_h = height;
    m_have = true;
    Refresh(false);                       // defer the actual render to OnPaint
}

void RgbViewport::SetOverlay(const std::vector<uint8_t>& rgba, int w, int h, double extent, double hfovDeg) {
    if (w <= 0 || h <= 0 || rgba.size() < std::size_t(w) * h * 4) { ClearOverlay(); return; }
    m_ovRgb.resize(std::size_t(w) * h * 3);
    m_ovAlpha.resize(std::size_t(w) * h);
    for (std::size_t i = 0; i < std::size_t(w) * h; i++) {
        m_ovRgb[i * 3] = rgba[i * 4]; m_ovRgb[i * 3 + 1] = rgba[i * 4 + 1]; m_ovRgb[i * 3 + 2] = rgba[i * 4 + 2];
        m_ovAlpha[i] = rgba[i * 4 + 3];
    }
    m_ovW = w;
    m_ovH = h;
    m_ovExtent = std::max(1.0, extent);
    m_ovHfov = hfovDeg;
    m_ovBitmap = wxBitmap();                 // rebuilt at the next paint
    Refresh(false);
}

void RgbViewport::SetOverlayMarker(bool show, double xn, double yn, const wxString& label) {
    m_ovMarker = show;
    m_ovMx = xn;
    m_ovMy = yn;
    m_ovLabel = label;
    Refresh(false);
}

void RgbViewport::ClearOverlay() {
    m_ovW = m_ovH = 0;
    m_ovExtent = 1.0;
    m_ovBitmap = wxBitmap();
    m_ovMarker = false;
    Refresh(false);
}

void RgbViewport::ClearImage() {
    m_have = false;
    m_det = okcli::DetectionResult();
    m_ovW = m_ovH = 0;
    m_ovMarker = false;
    Refresh(false);
}

void RgbViewport::OnPaint(wxPaintEvent&) {
    wxAutoBufferedPaintDC dc(this);
    dc.SetBackground(*wxBLACK_BRUSH);
    dc.Clear();
    if (!m_have || m_w <= 0 || m_h <= 0) return;

    const wxSize win = GetClientSize();
    if (win.x <= 0 || win.y <= 0) return;

    // Build a wxImage over our buffer (no copy: static data).
    wxImage img(m_w, m_h, m_buf.data(), /*static_data=*/true);
    double scale = 1.0;
    int offX = 0, offY = 0;
    const bool fit = m_scaleToFit || (m_ovW > 0 && m_ovExtent > 1.0);       // the wide acoustic field needs the whole picture to fit
    if (fit) {
        const double ext = (m_ovW > 0) ? m_ovExtent : 1.0;                   // wide acoustic field: the image shrinks to leave room for the map
        const double s = std::min(static_cast<double>(win.x) / (m_w * ext), static_cast<double>(win.y) / (m_h * ext));
        const int w = std::max(1, static_cast<int>(m_w * s));
        const int h = std::max(1, static_cast<int>(m_h * s));
        wxBitmap bmp(img.Scale(w, h, wxIMAGE_QUALITY_NORMAL));
        offX = (win.x - w) / 2;
        offY = (win.y - h) / 2;
        scale = s;
        dc.DrawBitmap(bmp, offX, offY, false);
    } else {
        // 1:1 (Original): draw centered at native size (clipped by the panel if larger).
        wxBitmap bmp(img);
        offX = (win.x - m_w) / 2;
        offY = (win.y - m_h) / 2;
        dc.DrawBitmap(bmp, offX, offY, false);
    }
    if (m_ovW > 0 && m_ovH > 0) {
        // Acoustic map: scaled (bilinear) to the area it covers (the image, or `extent` times the image), alpha-blended
        const double ext = fit ? m_ovExtent : 1.0;
        const int iw = fit ? std::max(1, int(m_w * scale)) : m_w, ih = fit ? std::max(1, int(m_h * scale)) : m_h;
        const int ow = std::max(1, int(iw * ext)), oh = std::max(1, int(ih * ext));
        const int ox = offX + (iw - ow) / 2, oy = offY + (ih - oh) / 2;            // the map is centred on the image
        if (!m_ovBitmap.IsOk() || m_ovBitmapSize != wxSize(ow, oh)) {
            wxImage ov(m_ovW, m_ovH);
            std::memcpy(ov.GetData(), m_ovRgb.data(), m_ovRgb.size());
            ov.SetAlpha();
            std::memcpy(ov.GetAlpha(), m_ovAlpha.data(), m_ovAlpha.size());
            m_ovBitmap = wxBitmap(ov.Scale(ow, oh, wxIMAGE_QUALITY_BILINEAR));
            m_ovBitmapSize = wxSize(ow, oh);
        }
        dc.DrawBitmap(m_ovBitmap, ox, oy, true);
        if (ext > 1.0) {
            // wide field: frame of the camera image and graticule in degrees (position = tan(angle) / tan(half field of view) in the image plane)
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetPen(wxPen(wxColour(255, 255, 255), 1, wxPENSTYLE_SHORT_DASH));
            dc.DrawRectangle(offX, offY, iw, ih);
            const double tx = std::tan(m_ovHfov * 3.14159265358979 / 360.0);
            dc.SetPen(wxPen(wxColour(120, 130, 140), 1, wxPENSTYLE_DOT));
            dc.SetFont(GetFont().Smaller());
            dc.SetTextForeground(wxColour(170, 180, 190));
            for (int deg = -75; deg <= 75; deg += 15) {
                if (deg == 0) continue;
                const double t = std::tan(deg * 3.14159265358979 / 180.0) / tx;                // in half-widths of the image
                const int x = offX + iw / 2 + int(t * iw / 2);
                if (x > ox && x < ox + ow) { dc.DrawLine(x, oy, x, oy + oh); dc.DrawText(wxString::Format("%+d", deg), x + 2, oy + 2); }
                const int y = offY + ih / 2 + int(t * iw / 2);                                  // same tangent scale vertically
                if (y > oy && y < oy + oh) { dc.DrawLine(ox, y, ox + ow, y); dc.DrawText(wxString::Format("%+d", -deg), ox + 2, y + 1); }
            }
            dc.SetPen(wxPen(wxColour(120, 130, 140), 1, wxPENSTYLE_SOLID));
            dc.DrawRectangle(ox, oy, ow, oh);
        }
        if (m_ovMarker) {
            const int mx = ox + int((m_ovMx + 1) / 2 * ow), my = oy + int((m_ovMy + 1) / 2 * oh);
            dc.SetPen(wxPen(*wxWHITE, 2));
            dc.DrawLine(mx - 12, my, mx + 12, my);
            dc.DrawLine(mx, my - 12, mx, my + 12);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.DrawCircle(mx, my, 8);
            if (!m_ovLabel.IsEmpty()) {
                dc.SetFont(GetFont().Bold());
                const wxSize ts = dc.GetTextExtent(m_ovLabel);
                dc.SetBrush(wxBrush(wxColour(0, 0, 0, 170)));
                dc.SetPen(*wxTRANSPARENT_PEN);
                dc.DrawRectangle(mx + 14, my - ts.y - 4, ts.x + 8, ts.y + 4);
                dc.SetTextForeground(*wxWHITE);
                dc.DrawText(m_ovLabel, mx + 18, my - ts.y - 2);
            }
        }
    }
    if (!m_det.objects.empty() && m_det.imageW > 0 && m_det.imageH > 0) {
        // Detection boxes: image pixels of the analysed frame -> screen. One colour per class.
        const double kx = scale * m_w / m_det.imageW, ky = scale * m_h / m_det.imageH;
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        wxFont font = GetFont();
        font.SetWeight(wxFONTWEIGHT_BOLD);
        dc.SetFont(font);
        for (const okcli::Detection& d : m_det.objects) {
            const int hue = (d.classId * 47) % 360;
            wxImage::HSVValue hsv(hue / 360.0, 0.85, 1.0);
            const wxImage::RGBValue rgb = wxImage::HSVtoRGB(hsv);
            const wxColour col(rgb.red, rgb.green, rgb.blue);
            dc.SetPen(wxPen(col, 2));
            const int x = offX + int(d.x * kx), y = offY + int(d.y * ky);
            dc.DrawRectangle(x, y, std::max(1, int(d.w * kx)), std::max(1, int(d.h * ky)));
            const wxString label = wxString::Format("%s %d%%", wxString::FromUTF8(d.label), int(d.score * 100 + 0.5f));
            const wxSize ts = dc.GetTextExtent(label);
            const int ly = std::max(0, y - ts.y - 2);
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(col));
            dc.DrawRectangle(x, ly, ts.x + 6, ts.y + 2);
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetTextForeground(*wxBLACK);
            dc.DrawText(label, x + 3, ly + 1);
        }
    }
}
