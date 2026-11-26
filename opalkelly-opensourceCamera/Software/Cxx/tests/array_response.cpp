// Reponse spatiale (fonction d'etalement) du reseau de 64 micros DARWIN : largeur du lobe principal et niveau des lobes
// secondaires / fantomes sur tout l'hemisphere avant, en fonction de la frequence et de la direction.
// Calcul narrow-band sans bruit : AF(d) = |sum_m exp(j 2 pi f p_m . (d - d0) / c)|^2 / 64^2.
// Build : g++ -std=c++17 -O2 -I../src array_response.cpp -o array_response && ./array_response
#include <cmath>
#include <cstdio>
#include <vector>

#include "AcousticCamera.h"

using namespace okcli;

int main() {
    const auto g = darwinMicGeometry();
    const double C = 343.0, PI = acoustic_detail::kPi;
    // aperture and spacing
    double dmax = 0, dminAvg = 0;
    for (int i = 0; i < 64; i++) {
        double nn = 1e9;
        for (int j = 0; j < 64; j++) {
            if (i == j) continue;
            const double d = std::hypot(g[i].x - g[j].x, g[i].y - g[j].y);
            nn = std::min(nn, d);
            dmax = std::max(dmax, d);
        }
        dminAvg += nn / 64;
    }
    std::printf("aperture (largest distance between two microphones) %.1f mm, mean nearest-neighbour spacing %.1f mm\n\n", dmax, dminAvg);
    std::printf("%7s %9s | %-24s | %-26s\n", "f (kHz)", "source at", "-3 dB width (az x el)", "highest other lobe (inside the front hemisphere)");
    for (double fk : {5.0, 10.0, 20.0, 40.0}) {
        for (double azDeg : {0.0, 30.0, 60.0, 75.0}) {
            const double f = fk * 1e3;
            const double az0 = azDeg * PI / 180;
            const double u0 = std::sin(az0), v0 = 0.0;              // direction cosines (x, y); z = sqrt(1-u^2-v^2)
            // response on the (u, v) disc
            const int N = 361; const double step = 2.0 / (N - 1);
            std::vector<float> R(std::size_t(N) * N, -100.0f);
            for (int iy = 0; iy < N; iy++)
                for (int ix = 0; ix < N; ix++) {
                    const double u = -1 + ix * step, v = -1 + iy * step;
                    if (u * u + v * v > 1.0) continue;
                    double re = 0, im = 0;
                    for (int m = 0; m < 64; m++) {
                        const double ph = 2 * PI * f * ((g[m].x * (u - u0)) + g[m].y * (v - v0)) * 1e-3 / C;
                        re += std::cos(ph); im += std::sin(ph);
                    }
                    R[std::size_t(iy) * N + ix] = float(10 * std::log10((re * re + im * im) / (64.0 * 64.0) + 1e-12));
                }
            auto at = [&](double u, double v) {
                const int ix = int(std::lround((u + 1) / step)), iy = int(std::lround((v + 1) / step));
                return (ix < 0 || iy < 0 || ix >= N || iy >= N) ? -100.0f : R[std::size_t(iy) * N + ix]; };
            // half-power widths in degrees (along az: u axis, along el: v axis), measured from the peak
            auto halfWidth = [&](bool alongU) {
                double lo = 0, hi = 0;
                for (int dir = -1; dir <= 1; dir += 2) {
                    double t = 0;
                    while (t < 1.2 && at(alongU ? u0 + dir * t : u0, alongU ? v0 : v0 + dir * t) > -3.0f) t += step / 2;
                    (dir < 0 ? lo : hi) = t;
                }
                // convert the two edges to angles
                if (alongU) {
                    const double a1 = std::asin(std::max(-1.0, std::min(1.0, u0 - lo))), a2 = std::asin(std::max(-1.0, std::min(1.0, u0 + hi)));
                    return (a2 - a1) * 180 / PI;
                }
                return (std::asin(std::min(1.0, hi)) + std::asin(std::min(1.0, lo))) * 180 / PI;
            };
            const double wAz = halfWidth(true), wEl = halfWidth(false);
            // other lobes: highest value farther than 1.5 x the largest half-width from the peak (in direction cosines)
            const double rExcl = 1.5 * std::max(std::sin(wAz * PI / 360), std::sin(wEl * PI / 360)) * 2;
            float best = -100; double bu = 0, bv = 0;
            for (int iy = 1; iy < N - 1; iy++)
                for (int ix = 1; ix < N - 1; ix++) {
                    const double u = -1 + ix * step, v = -1 + iy * step;
                    if (u * u + v * v > 1.0 || std::hypot(u - u0, v - v0) < rExcl) continue;
                    const float c = R[std::size_t(iy) * N + ix];
                    if (c > best && c >= R[std::size_t(iy) * N + ix - 1] && c >= R[std::size_t(iy) * N + ix + 1] && c >= R[std::size_t(iy - 1) * N + ix] && c >= R[std::size_t(iy + 1) * N + ix]) { best = c; bu = u; bv = v; }
                }
            std::printf("%7.0f %7.0f deg | %6.1f x %-6.1f deg       | %6.1f dB at az %+4.0f el %+4.0f\n", fk, azDeg, wAz, wEl, best,
                        std::asin(std::max(-1.0, std::min(1.0, bu / std::max(1e-9, std::sqrt(1 - bv * bv))))) * 180 / PI, -std::asin(bv) * 180 / PI);
        }
        std::printf("\n");
    }
}
