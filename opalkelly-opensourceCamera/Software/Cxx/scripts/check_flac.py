#!/usr/bin/env python3
"""Verifie que des fichiers FLAC enregistres par l'application sont lisibles par ffmpeg (et donc par les lecteurs / editeurs qui s'en servent),
et, avec --fix, les reencode.

Contexte : jusqu'au correctif, l'application laissait ffmpeg choisir 16384 echantillons par bloc a ces frequences d'echantillonnage. Pour 8 voies
de 24 bits, une trame fait alors jusqu'a ~270 Ko, et le lecteur FLAC de ffmpeg ne rend AUCUN son pour de tels fichiers (silence / fichier vide),
alors que libFLAC les lit sans probleme : les groupes de voies bruyants sont touches, les groupes calmes ou morts passent.

Usage :
  check_flac.py DOSSIER_OU_FICHIERS...            liste les fichiers que ffmpeg ne sait pas lire
  check_flac.py --fix DOSSIER_OU_FICHIERS...      les reencode en place (original conserve en .orig.flac) : decodage par le
                                                  programme `flac` (libFLAC) puis encodage ffmpeg avec -frame_size 4096.
Necessite ffmpeg, ffprobe et (pour --fix) le programme `flac` (https://xiph.org/flac/). Stdlib seulement.
"""
import argparse, glob, os, subprocess, sys, tempfile


def flac_total_samples(path):
    with open(path, "rb") as f:
        h = f.read(42)
    if h[:4] != b"fLaC":
        raise ValueError("pas un FLAC")
    channels = ((h[20] >> 1) & 7) + 1
    bits = (((h[20] & 1) << 4) | (h[21] >> 4)) + 1
    total = ((h[21] & 15) << 32) | int.from_bytes(h[22:26], "big")
    return channels, bits, total


def ffmpeg_reads(path):
    ch, bits, total = flac_total_samples(path)
    p = subprocess.run(["ffmpeg", "-v", "error", "-i", path, "-f", "s32le", "-"], capture_output=True)
    got = len(p.stdout) // (4 * ch)
    return got, total


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+")
    ap.add_argument("--fix", action="store_true")
    a = ap.parse_args()
    files = []
    for p in a.paths:
        files += sorted(glob.glob(os.path.join(p, "**", "*.flac"), recursive=True)) if os.path.isdir(p) else [p]
    files = [f for f in files if not f.endswith(".orig.flac")]
    bad = 0
    for f in files:
        try:
            got, total = ffmpeg_reads(f)
        except Exception as e:
            print("ERREUR %s : %s" % (f, e)); bad += 1; continue
        if got >= total:
            print("ok       %s" % f)
            continue
        bad += 1
        print("ILLISIBLE %s : ffmpeg lit %d echantillons sur %d" % (f, got, total))
        if a.fix:
            tmp = tempfile.mkdtemp()
            wav = os.path.join(tmp, "x.wav")
            out = os.path.join(tmp, "y.flac")
            if subprocess.run(["flac", "-d", "-s", "-f", "-o", wav, f]).returncode:
                print("   echec du decodage libFLAC (programme `flac` installe ?)"); continue
            r = subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", wav, "-i", f, "-map", "0:a", "-map_metadata", "1", "-c:a", "flac", "-compression_level", "5",
                                "-lpc_type", "levinson", "-lpc_passes", "1", "-max_prediction_order", "32", "-frame_size", "4096", out])
            if r.returncode or ffmpeg_reads(out)[0] < total:
                print("   echec du reencodage"); continue
            os.replace(f, f[:-5] + ".orig.flac")
            os.replace(out, f)
            print("   reencode (original : %s)" % (f[:-5] + ".orig.flac"))
    print("%d fichier(s) sur %d a corriger." % (bad, len(files)))
    return 1 if bad and not a.fix else 0


if __name__ == "__main__":
    sys.exit(main())
