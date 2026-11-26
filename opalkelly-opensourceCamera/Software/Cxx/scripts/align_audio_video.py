#!/usr/bin/env python3
"""Aligne les images d'un enregistrement video (<session>_video.csv) sur les echantillons audio (<session>_NNN.wav / .csv).

Principe : l'horloge FPGA (ticks de 99,96 MHz) est commune a l'audio et a la video.
  * chaque paquet audio (ligne de <session>_NNN.csv) porte le timestamp `ts` de son 1er echantillon et le dernier debut de
    trame video vu par le FPGA (`video_frames` = numero, `video_ts` = instant) : les lignes donnent donc la TABLE de tous les
    debuts de trame video, numero -> instant ;
  * chaque ligne de <session>_video.csv porte `sof_count` : le numero de debut de trame que le FPGA avait compte quand le PC a
    lu l'image. L'image a ete exposee `latency` debuts de trame plus tot (constante de quelques images) : n = sof_count - latency ;
  * un instant T (ticks) correspond dans un fichier WAV (ou dans chacun des 8 FLAC d'un segment : meme indice) a l'echantillon  first_frame + (T - ts) / (528 * decimation).

Usage :
  align_audio_video.py SESSION [--latency N] [--out aligned.csv]
  align_audio_video.py SESSION --clap-frame K --clap-wav-seg 0 --clap-wav-sec 12.345     (calibration : donne --latency)
SESSION = chemin sans suffixe, ex. D:/rec/okcam_20261117_184751  (fichiers SESSION_000.csv, SESSION_video.csv ...)
Stdlib seulement.
"""
import argparse, bisect, csv, glob, os, struct, sys

TICKS_PER_SAMPLE = 528            # horloge 99,96 MHz / 528 = 189 318,18 echantillons/s (a pleine cadence)
TICK_HZ = 99.96e6


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def wav_rate(path):
    with open(path, "rb") as f:
        h = f.read(120)
    return struct.unpack_from("<I", h, 60)[0]           # nSamplesPerSec du chunk fmt (le bext suit, l audio commence a 714 octets)


def flac_rate(path):
    with open(path, "rb") as f:
        h = f.read(22)
    if h[:4] != b"fLaC":
        raise ValueError("pas un fichier FLAC : " + path)
    return (h[18] << 12) | (h[19] << 4) | (h[20] >> 4)       # STREAMINFO : frequence d'echantillonnage sur 20 bits


class AudioIndex:
    """Paquets de tous les segments + table des debuts de trame video."""

    def __init__(self, session):
        self.segments = sorted(glob.glob(session + "_[0-9][0-9][0-9].csv"))
        if not self.segments:
            sys.exit("aucun fichier %s_NNN.csv" % session)
        wav0 = self.segments[0][:-4] + ".wav"                 # enregistrement WAV, ou 8 fichiers FLAC (<segment>_ch01-08.flac)
        flac0 = self.segments[0][:-4] + "_ch01-08.flac"
        rate = wav_rate(wav0) if os.path.exists(wav0) else flac_rate(flac0) if os.path.exists(flac0) else 189318
        self.decimation = max(1, round(189318 / rate))
        self.tps = TICKS_PER_SAMPLE * self.decimation     # ticks par echantillon du fichier
        self.packets = []                                  # (ts, segment, first_frame, nsamples_in_file)
        sof = {}
        for si, path in enumerate(self.segments):
            rows = read_csv(path)
            for i, r in enumerate(rows):
                ts, ff = int(r["ts"]), int(r["first_frame"])
                nxt = int(rows[i + 1]["first_frame"]) if i + 1 < len(rows) else None
                self.packets.append((ts, si, ff, nxt))
                if int(r["video_frames"]) > 0:
                    sof[int(r["video_frames"])] = int(r["video_ts"])
        self.packets.sort()
        self.ts_list = [p[0] for p in self.packets]
        self.sof = sof                                      # numero de debut de trame -> ticks
        self.t0 = self.packets[0][0]

    def locate(self, ticks):
        """(segment, indice d'echantillon fractionnaire dans le WAV) de l'instant `ticks`, ou None hors enregistrement."""
        i = bisect.bisect_right(self.ts_list, ticks) - 1
        if i < 0:
            return None
        ts, seg, ff, _ = self.packets[i]
        return seg, ff + (ticks - ts) / self.tps

    def ticks_of(self, seg, sample):
        """Inverse : instant (ticks) de l'echantillon `sample` du segment `seg`."""
        best = None
        for ts, s, ff, _ in self.packets:
            if s == seg and ff <= sample:
                best = (ts, ff)
        if best is None:
            return None
        return best[0] + (sample - best[1]) * self.tps

    def sof_ticks(self, n):
        return self.sof.get(n)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("session")
    ap.add_argument("--latency", type=int, default=0, help="debuts de trame entre l'exposition et la lecture de l'image (calibration)")
    ap.add_argument("--out", help="CSV de sortie (defaut : <session>_aligned.csv)")
    ap.add_argument("--clap-frame", type=int, help="numero d'image (colonne frame) ou le clap est visible pour la 1re fois")
    ap.add_argument("--clap-wav-seg", type=int, default=0, help="segment WAV ou le clap s'entend")
    ap.add_argument("--clap-wav-sec", type=float, help="instant du clap dans ce WAV, en secondes depuis son debut")
    a = ap.parse_args()

    audio = AudioIndex(a.session)
    video = read_csv(a.session + "_video.csv")
    rate = TICK_HZ / audio.tps
    print("audio : %d segments, decimation %d, %.2f echantillons/s, %d debuts de trame connus" %
          (len(audio.segments), audio.decimation, rate, len(audio.sof)))

    if a.clap_frame is not None:
        row = next((r for r in video if int(r["frame"]) == a.clap_frame), None)
        if row is None or a.clap_wav_sec is None:
            sys.exit("--clap-frame et --clap-wav-sec sont necessaires ; image absente ?")
        t_clap = audio.ticks_of(a.clap_wav_seg, a.clap_wav_sec * rate)
        # dernier debut de trame avant le clap : celui de l'image ou il apparait
        n_clap = max((n for n, t in audio.sof.items() if t <= t_clap), default=None)
        if n_clap is None:
            sys.exit("pas de debut de trame video avant le clap")
        latency = int(row["sof_count"]) - n_clap
        print("calibration : image %d (sof_count %s) <-> debut de trame %d  =>  --latency %d" %
              (a.clap_frame, row["sof_count"], n_clap, latency))
        print("precision : +-1 image (une trame = %.1f ms) ; un flash + bip sur plusieurs evenements l'affine." %
              (1000 * (audio.sof_ticks(n_clap + 1) - audio.sof_ticks(n_clap)) / TICK_HZ if audio.sof_ticks(n_clap + 1) else 33.3))
        return

    out = a.out or a.session + "_aligned.csv"
    n_ok = 0
    with open(out, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["frame", "sof_count", "sof_number", "ticks", "t_audio_s", "wav_segment", "wav_sample", "wav_time_s", "part"])
        for r in video:
            n = int(r["sof_count"]) - a.latency if r["sof_count"] not in ("", None) else None
            t = audio.sof_ticks(n) if n is not None else None
            loc = audio.locate(t) if t is not None else None
            if loc is None:
                w.writerow([r["frame"], r["sof_count"], n, "", "", "", "", "", r.get("part", "")])
                continue
            n_ok += 1
            seg, sample = loc
            w.writerow([r["frame"], r["sof_count"], n, t, "%.6f" % ((t - audio.t0) / TICK_HZ), seg, "%.2f" % sample,
                        "%.6f" % (sample / rate), r.get("part", "")])
    print("%d images sur %d alignees -> %s" % (n_ok, len(video), out))


if __name__ == "__main__":
    main()
