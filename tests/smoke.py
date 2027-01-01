#!/usr/bin/env python3
"""Smoke test for folksentia: synthesise small WAV files, run the binary and
check the JSON. Standard library only.

  tests/smoke.py builddir/folksentia      (or: meson test -C builddir)
"""

import base64
import json
import math
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import wave

BINARY = os.path.abspath(sys.argv[1]) if len(sys.argv) > 1 else "builddir/folksentia"
failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures.append(what)


def write_wav(path, rate, channels, samples):
    """samples: list of floats in -1..1 (interleaved when stereo)."""
    with wave.open(path, "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b"".join(struct.pack("<h", max(-32768, min(32767, round(s * 32767))))
                               for s in samples))


def clicks(rate=44100, bpm=120.0, seconds=20.0, lead=1.0, tail=0.5):
    """Click track: a 1 kHz click on every beat, plus a 60 Hz bass hit on the
    first beat of each 4/4 bar. `lead`/`tail` seconds of digital silence."""
    n_lead, n_body, n_tail = int(lead * rate), int(seconds * rate), int(tail * rate)
    body = [0.0] * n_body
    period = 60.0 / bpm
    beat = 0
    while beat * period < seconds - 0.2:
        start = int(beat * period * rate)
        for k in range(int(0.03 * rate)):
            body[start + k] += 0.5 * math.sin(2 * math.pi * 1000 * k / rate) * math.exp(-k / (0.008 * rate))
        if beat % 4 == 0:
            for k in range(int(0.15 * rate)):
                body[start + k] += 0.4 * math.sin(2 * math.pi * 60 * k / rate) * math.exp(-k / (0.05 * rate))
        beat += 1
    return [0.0] * n_lead + body + [0.0] * n_tail


def tune_form(rate=22050, form="AAABBB", bar_beats=4, beat=0.5, bars=8):
    """A played tune: each letter is one pass of `bars` bars of quarter notes
    (a sine with two overtones per note, a click on each beat, a bass note on
    each bar). Tunes A and B use different notes, and the two halves of a
    tune differ, so one pass is the shortest repeat."""
    rnd = random.Random(7)
    notes = {k: [rnd.choice([0, 2, 4, 5, 7, 9, 11, 12, 14]) + (0 if k == "A" else 1) for _ in range(bars * bar_beats)]
             for k in set(form)}
    n_beat = int(beat * rate)
    out = []
    for k in form:
        for i, semis in enumerate(notes[k]):
            f0 = 440 * 2 ** (semis / 12)
            fb = 110 * 2 ** ((notes[k][i - i % bar_beats] % 12) / 12)
            for m in range(n_beat):
                x = m / rate
                env = math.exp(-x / 0.25)
                v = 0.25 * env * (math.sin(2 * math.pi * f0 * x) + 0.4 * math.sin(4 * math.pi * f0 * x)
                                  + 0.2 * math.sin(6 * math.pi * f0 * x))
                if m < int(0.02 * rate):
                    v += 0.3 * math.sin(2 * math.pi * 2000 * x) * math.exp(-x / 0.004)
                if i % bar_beats == 0:
                    v += 0.2 * math.exp(-x / 0.3) * math.sin(2 * math.pi * fb * x)
                out.append(v)
    return out


def run(*args):
    p = subprocess.run([BINARY, *args], capture_output=True)
    out = None
    if p.stdout:
        try:
            out = json.loads(p.stdout)
        except json.JSONDecodeError as e:
            check(False, f"valid JSON from {args}: {e}")
    return p.returncode, out, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def near(value, target, tol):
    return value is not None and abs(value - target) <= tol


def main():
    tmp = tempfile.mkdtemp(prefix="folksentia-test-")
    j = lambda name: os.path.join(tmp, name)

    mono = clicks()
    write_wav(j("clicks.wav"), 44100, 2, [s for s in mono for _ in range(2)])
    write_wav(j("silence.wav"), 48000, 1, [0.0] * 48000 * 3)
    rnd = random.Random(1)
    noisy = [rnd.uniform(-0.002, 0.002) for _ in range(2 * 44100)]  # about -59 dBFS
    noisy += [0.5 * math.sin(2 * math.pi * 440 * k / 44100) for k in range(44100)]
    write_wav(j("noisy.wav"), 44100, 1, noisy)
    with open(j("broken.wav"), "wb") as f:
        f.write(b"RIFF not really a wav file")

    # Click track: tempo, beats, downbeats, silence, schema.
    rc, out, text, _ = run("--downbeats", "--meter", "4", "--waveform=10", "--onsets", j("clicks.wav"))
    check(rc == 0, "clicks: exit 0")
    check(isinstance(out, dict) and out["schema"] == 2, "clicks: single object, schema 2")
    check(near(out["bpm"], 120, 2), f"clicks: bpm ~120 (got {out['bpm']})")
    check(near(out["duration"], 21.5, 0.01), f"clicks: duration 21.5 s (got {out['duration']})")
    check(near(out["silence"]["leadMs"], 1000, 10), f"clicks: leadMs ~1000 (got {out['silence']['leadMs']})")
    check(near(out["silence"]["tailMs"], 970, 20), f"clicks: tailMs ~970 (got {out['silence']['tailMs']})")
    check(out["silence"]["thresholdDb"] == -100, "clicks: default silence threshold -100")
    check(len(out["beats"]) >= 30, f"clicks: beats found ({len(out['beats'])})")
    beats_text = re.search(r'"beats": \[([^\]]*)\]', text).group(1)
    check(all(re.fullmatch(r"\d+\.\d{3}", b.strip()) for b in beats_text.split(",")),
          "clicks: beats printed with 3 decimals")
    check(out["downbeatMeter"] == 4, f"clicks --meter 4: downbeatMeter 4 (got {out['downbeatMeter']})")
    db = out["downbeatIndexes"]
    check(db is not None and all(b - a == 4 for a, b in zip(db, db[1:])), f"clicks: downbeats every 4 beats ({db})")
    if db:
        # bass hits are at 1 s + multiples of 2 s
        phase = (out["beats"][db[0]] - 1.0) % 2.0
        check(min(phase, 2.0 - phase) < 0.07, f"clicks: downbeats on the bass hits (offset {phase:.3f} s)")
    on = out["onsets"]
    check(on is not None and on["schema"] == 2 and len(on["timesMs"]) == len(on["strengths"]),
          "clicks: onsets object")
    if on:
        click_ms = [1000 + 500 * k for k in range(40)]
        hit = sum(any(abs(t - c) <= 15 for t in on["timesMs"]) for c in click_ms)
        check(hit >= 38 and len(on["timesMs"]) <= 44, f"clicks: an onset on each click ({hit}/40, {len(on['timesMs'])} onsets)")
        check(all(1 <= v <= 255 for v in on["strengths"]) and max(on["strengths"]) == 255,
              "clicks: onset strengths 1..255, strongest 255")
        check(on["timesMs"] == sorted(on["timesMs"]), "clicks: onsets in time order")
    check(out["waveform"]["bins"] == 10 and max(out["waveform"]["peaks"]) == 255, "clicks: waveform")
    check(out["loudness"]["integratedLufs"] is not None and out["loudness"]["truePeakDbtp"] is not None,
          "clicks: loudness measured")
    for field in ("key_pitch", "key_mode", "key_strength", "tuning_frequency", "tuning_cents", "tuning_spread_cents"):
        check(field in out, f"clicks: has {field}")
    check((out["key_pitch"] is None) == (out["key_strength"] < 0.6), "clicks: key null exactly when strength < 0.6")

    # Equal clicks: the onsets give the beat but no bar, so the bar is a whole
    # number of beats.
    rh = out["rhythm"]
    beats_per_bar = rh and rh["barSec"] / 0.5
    check(rh is not None and rh["schema"] == 2 and near(beats_per_bar, round(beats_per_bar), 0.05)
          and near(rh["barsPerMin"], 60 / rh["barSec"], 0.1),
          f"clicks: rhythm bar is a whole number of beats ({rh and (rh['barPulses'], rh['pulseSec'], rh['barSec'])})")
    check(rh is not None and rh["accents"]["energy"][0] == 1
          and len(rh["accents"]["energy"]) == rh["barPulses"] == len(rh["accents"]["bass"]),
          "clicks: one accent value per pulse, strongest first")
    check(rh is not None and len(rh["tempoCurve"]) == 1 and rh["tempoCurve"][0]["startSec"] == 0,
          "clicks: one tempo curve point for a file under 30 s")

    # Accented clicks in 3/4 at 150 BPM (loud first beat): bar of 3 beats, 1.2 s.
    rate, n = 44100, 44100 * 40
    waltz = [0.0] * n
    for b in range(int(40 / 0.4) - 1):
        start, amp = int(b * 0.4 * rate), (0.8 if b % 3 == 0 else 0.15)
        for k in range(int(0.03 * rate)):
            waltz[start + k] += amp * math.sin(2 * math.pi * 1000 * k / rate) * math.exp(-k / (0.008 * rate))
    write_wav(j("waltz.wav"), rate, 1, waltz)
    rc, w, _, _ = run(j("waltz.wav"))
    wr = w["rhythm"]
    check(wr is not None and near(wr["barSec"], 1.2, 0.05) and near(wr["barsPerMin"], 50, 2),
          f"accented 3/4 clicks: bar 1.2 s ({wr and (wr['barPulses'], wr['pulseSec'], wr['barSec'])})")
    e = wr and wr["accents"]["energy"]
    check(e is not None and e[0] == 1 and all(v < 0.6 for v in e[1:]),
          f"accented 3/4 clicks: one loud beat per bar in the accents ({e})")
    check("onsets" not in w and "downbeatMeter" not in w, "accented 3/4 clicks: no onsets, no downbeatMeter by default")
    # Meter from the measured bar; the onsets give the phase (no bass).
    rc, w, _, _ = run("--downbeats", j("waltz.wav"))
    wd = w["downbeatIndexes"]
    check(w["downbeatMeter"] == 3, f"accented 3/4 clicks: downbeatMeter 3 from the bar (got {w['downbeatMeter']})")
    check(wd is not None and all(b - a == 3 for a, b in zip(wd, wd[1:])), f"accented 3/4 clicks: downbeats every 3 beats ({wd})")
    if wd:
        phase = w["beats"][wd[0]] % 1.2
        check(min(phase, 1.2 - phase) < 0.07, f"accented 3/4 clicks: downbeats on the loud beats (offset {phase:.3f} s)")

    # Grouping: loud clicks on the beat starts of an uneven bar, soft clicks
    # on the other pulses. Equal clicks have no grouping.
    def grouped(pattern, pulse, soft, seconds=60):
        bar, starts, pos = sum(pattern), set(), 0
        for g in pattern:
            starts.add(pos)
            pos += g
        x = [0.0] * (rate * seconds)
        for b in range(int(seconds / pulse) - 1):
            start, amp = int(b * pulse * rate), (0.8 if b % bar in starts else soft)
            for k in range(int(0.03 * rate)):
                x[start + k] += amp * math.sin(2 * math.pi * 1000 * k / rate) * math.exp(-k / (0.008 * rate))
        return x

    def rotations(g):
        return [g[i:] + g[:i] for i in range(len(g))]

    check(wr is not None and wr["grouping"] is None, f"accented 3/4 clicks: no grouping ({wr and wr['grouping']})")
    for name, pattern, pulse in (("3+2", [3, 2], 0.2), ("3+3+2+3", [3, 3, 2, 3], 0.15)):
        write_wav(j("grouped.wav"), rate, 1, grouped(pattern, pulse, 0.3))
        rc, g, _, _ = run(j("grouped.wav"))
        gr = g["rhythm"] and g["rhythm"]["grouping"]
        check(gr is not None and gr["parts"] in rotations(pattern) and 0 < gr["score"] <= 1,
              f"{name} clicks: grouping {name} ({g['rhythm'] and (g['rhythm']['barPulses'], gr)})")
    write_wav(j("grouped.wav"), rate, 1, grouped([2, 2, 2, 2], 0.2, 0.3))
    rc, g, _, _ = run(j("grouped.wav"))
    check(g["rhythm"] is None or g["rhythm"]["grouping"] is None,
          f"2+2+2+2 clicks: no grouping ({g['rhythm'] and g['rhythm']['grouping']})")

    # Tempo stability: steady clicks barely move; clicks speeding up from 100
    # to 125 BPM over 60 s drift and have a positive slope.
    st = rh and rh["tempoStability"]
    check(st is not None and st["jitterPct"] is not None and st["jitterPct"] < 1.5
          and st["driftPct"] is not None and st["driftPct"] < 2 and abs(st["slopePctPerMin"]) < 2,
          f"clicks: steady tempo ({st})")
    rate, t, accel = 22050, 0.0, [0.0] * (61 * 22050)
    while t < 60:
        start = int(t * rate)
        for k in range(int(0.03 * rate)):
            accel[start + k] += 0.5 * math.sin(2 * math.pi * 1000 * k / rate) * math.exp(-k / (0.008 * rate))
        t += 60 / (100 + 25 * t / 60)
    write_wav(j("accel.wav"), rate, 1, accel)
    rc, out, _, _ = run(j("accel.wav"))
    st = out["rhythm"] and out["rhythm"]["tempoStability"]
    check(st is not None and st["driftPct"] is not None and 12 < st["driftPct"] < 25
          and 15 < st["slopePctPerMin"] < 30, f"accelerating clicks: drift and positive slope ({st})")

    # Microtiming: eighth notes at 120 BPM, a bass hit on each bar. Straight,
    # lilted (60:40), and straight with random timing errors of up to 5 % of a
    # beat on the off-beats.
    def eighths(second, jitter=0.0, rate=22050, seconds=60):
        rng, out, beat = random.Random(2), [0.0] * ((seconds + 1) * rate), 0.5
        for b in range(int(seconds / beat)):
            for pos, amp in ((0, 0.5), (second + rng.uniform(-jitter, jitter), 0.3)):
                start = int((b + pos) * beat * rate)
                for k in range(int(0.03 * rate)):
                    out[start + k] += amp * math.sin(2 * math.pi * 1000 * k / rate) * math.exp(-k / (0.008 * rate))
            if b % 4 == 0:
                start = int(b * beat * rate)
                for k in range(int(0.15 * rate)):
                    out[start + k] += 0.4 * math.sin(2 * math.pi * 60 * k / rate) * math.exp(-k / (0.05 * rate))
        return out
    micro = {}
    for name, second, jitter in (("straight", 0.5, 0), ("lilted", 0.6, 0), ("jittered", 0.5, 0.05)):
        write_wav(j(name + ".wav"), 22050, 1, eighths(second, jitter))
        rc, out, _, _ = run(j(name + ".wav"))
        micro[name] = out["rhythm"] and out["rhythm"]["microtiming"]
    m = micro["straight"]
    check(m is not None and m["perBeat"] == 2 and m["withinBarPct"] < 1 and m["acrossBarsPct"] < 1.5
          and m["npvi"] < 10, f"straight eighths: even and steady ({m})")
    m = micro["lilted"]
    check(m is not None and 3 < m["withinBarPct"] < 7 and m["acrossBarsPct"] < 1.5
          and any(near(v * m["beatsPerBar"] % 1, 0.6, 0.03) for v in m["profile"]),
          f"lilted eighths (60:40): uneven but steady, off-beat at 0.6 ({m})")
    m = micro["jittered"]
    # +-5 % on every second note: median absolute deviation 2.5 % there, 1.25 %
    # averaged over all notes.
    check(m is not None and m["acrossBarsPct"] > 1 and m["acrossBarsPct"] > 3 * micro["straight"]["acrossBarsPct"],
          f"jittered eighths: varies from bar to bar ({m})")

    # Tempo must not depend on the analysis rate.
    rc, out, _, _ = run("-r", "16000", j("clicks.wav"))
    check(rc == 0 and near(out["bpm"], 120, 2), f"clicks -r 16000: bpm ~120 (got {out and out['bpm']})")

    rc, out, _, _ = run("--downbeats", "--meter", "3", j("clicks.wav"))
    check(rc == 0 and out["downbeatMeter"] == 3, "clicks --meter 3: exit 0, downbeatMeter 3")

    # Without --meter: the bass hits every 4 beats win over the measured bar.
    rc, out, _, _ = run("--downbeats", j("clicks.wav"))
    db = out["downbeatIndexes"]
    check(rc == 0 and out["downbeatMeter"] == 4 and db is not None and all(b - a == 4 for a, b in zip(db, db[1:])),
          f"clicks: meter 4 found without --meter ({out['downbeatMeter']}, {db})")

    # Digital silence: unknown values are null.
    rc, out, _, _ = run("--beats", "--downbeats", "--onsets", j("silence.wav"))
    check(rc == 0 and out["onsets"] is None, "silence: onsets null")
    check(rc == 0, "silence: exit 0")
    for field in ("bpm", "bpm_confidence", "key_pitch", "key_mode", "key_strength", "tuning_frequency", "tuning_cents",
                  "tuning_spread_cents", "spectral_complexity", "spectral_entropy"):
        check(out[field] is None, f"silence: {field} is null")
    check(out["silence"]["leadMs"] is None and out["silence"]["tailMs"] is None, "silence: lead/tail null")
    check(all(out["loudness"][k] is None for k in ("integratedLufs", "truePeakDbtp", "lraLu", "plrDb",
                                                   "noiseFloorLufs")), "silence: loudness null")
    check(out["beats"] == [] and out["downbeatIndexes"] is None, "silence: no beats, no downbeats")
    check(out["downbeatMeter"] is None, f"silence: downbeatMeter null, no default meter (got {out['downbeatMeter']})")
    check(out["rhythm"] is None, "silence: rhythm null")
    check(out["structure"] is None, "silence: structure null")
    check(near(out["duration"], 3, 0.001), "silence: duration 3 s")

    # Silence threshold: noise counts as sound by default, as silence at -50 dB.
    rc, out, _, _ = run(j("noisy.wav"))
    check(rc == 0 and near(out["silence"]["leadMs"], 0, 10), f"noisy: leadMs ~0 by default (got {out['silence']['leadMs']})")
    rc, out, _, _ = run("--silence-threshold", "-50", j("noisy.wav"))
    check(rc == 0 and near(out["silence"]["leadMs"], 2000, 10),
          f"noisy -s -50: leadMs ~2000 (got {out['silence']['leadMs']})")
    check(out["silence"]["thresholdDb"] == -50, "noisy -s -50: thresholdDb reported")
    # auto: the noise sits at the track's noise floor, so it is silence.
    rc, out, _, _ = run("--silence-threshold", "auto", j("noisy.wav"))
    lo = out["loudness"]
    check(rc == 0 and near(out["silence"]["leadMs"], 2000, 50) and -60 < out["silence"]["thresholdDb"] < -30,
          f"noisy -s auto: leadMs ~2000 (got {out['silence']['leadMs']} at {out['silence']['thresholdDb']} dB)")
    # -58.8 dBFS white noise: +3 dB for two channels, -0.7 dB BS.1770 offset,
    # about +4 dB from the K-weighting's high shelf.
    check(lo["noiseFloorLufs"] is not None and near(lo["noiseFloorLufs"], -53, 2),
          f"noisy: noise floor ~-53 LUFS (got {lo['noiseFloorLufs']})")
    rc, out, _, _ = run("-s", "auto", j("silence.wav"))
    check(rc == 0 and out["silence"]["thresholdDb"] == -100, "silence -s auto: falls back to -100 dB")

    # Tune structure: a tune of 8 bars played AAABBB (16 s per pass).
    write_wav(j("tune.wav"), 22050, 1, tune_form())
    rc, out, _, _ = run(j("tune.wav"))
    st = out.get("structure") if rc == 0 else None
    check(st is not None and near(st["tuneSec"], 16, 0.5),
          f"tune AAABBB: structure with a 16 s tune ({st and (st['tuneSec'], st['form'])})")
    if st:
        check(st["form"] in ("AAABBB", "AABBB", "AAABB"), f"tune AAABBB: form ({st['form']})")
        check(all(min(p["start"] % 16, 16 - p["start"] % 16) < 0.3 for p in st["passes"]),
              f"tune AAABBB: passes start on the tune ({[p['start'] for p in st['passes']]})")
        whole = lambda d: near(d % 16, 0, 0.3) or near(d % 16, 16, 0.3)
        check(st["jumps"] and all(j_["to"] < j_["from"] and whole(j_["from"] - j_["to"]) for j_ in st["jumps"]),
              f"tune AAABBB: jumps go back by whole passes ({[(j_['from'], j_['to']) for j_ in st['jumps']]})")
        label_at = {round(p["start"] / 16): p["label"] for p in st["passes"]}
        check(all(label_at.get(round(j_["from"] / 16), "end") in ("end", label_at.get(round(j_["to"] / 16)))
                  for j_ in st["jumps"]), "tune AAABBB: a jump lands where the same part follows")
    rc, out, _, _ = run(j("clicks.wav"))
    check(rc == 0 and out["structure"] is None, f"clicks: no tune, structure null ({out.get('structure') and out['structure']['form']})")

    # Output shape.
    rc, out, _, _ = run("--array", j("silence.wav"))
    check(rc == 0 and isinstance(out, list) and len(out) == 1, "--array: array for one file")
    rc, out, _, _ = run(j("silence.wav"), j("silence.wav"))
    check(rc == 0 and isinstance(out, list) and len(out) == 2, "two files: array")

    # Errors.
    rc, out, _, _ = run(j("silence.wav"), j("broken.wav"))
    check(rc == 1 and isinstance(out, list) and "error" in out[1] and "bpm" in out[0],
          "broken file: exit 1, error object, other file still analysed")
    for args in (["-r", "abc"], ["-r", "0"], ["-r", "22050"], ["-r"], ["--meter", "1"], ["--meter", "3.5"],
                 ["--silence-threshold", "5"], ["--waveform=0"], ["--nope"], []):
        rc, _, _, _ = run(*args, *([j("silence.wav")] if args and args != ["-r"] else []))
        check(rc == 2, f"bad usage {args}: exit 2")

    # Non-UTF-8 file name.
    raw = os.path.join(os.fsencode(tmp), b"caf\xe9.wav")
    with open(j("silence.wav"), "rb") as src, open(raw, "wb") as dst:
        dst.write(src.read())
    p = subprocess.run([os.fsencode(BINARY), raw], capture_output=True)
    out = json.loads(p.stdout.decode("utf-8"))
    check(p.returncode == 0 and out["file"].endswith("caf�.wav")
          and base64.b64decode(out["file_base64"]) == raw, "non-UTF-8 name: file and file_base64")

    # Tuning: steady 440 Hz vs. a tone that rises by 47 cents halfway.
    def tones(parts, rate=22050):
        out = []
        for hz, secs in parts:
            out += [0.3 * (math.sin(2 * math.pi * hz * k / rate) + 0.5 * math.sin(4 * math.pi * hz * k / rate))
                    for k in range(int(secs * rate))]
        return out
    write_wav(j("steady.wav"), 22050, 1, tones([(440, 70)]))
    write_wav(j("drift.wav"), 22050, 1, tones([(440, 35), (440 * 2 ** (47 / 1200), 35)]))
    rc, steady, _, _ = run(j("steady.wav"))
    rc2, drift, _, _ = run(j("drift.wav"))
    check(near(steady["tuning_frequency"], 440, 1) and near(steady["tuning_spread_cents"], 0, 5),
          f"steady tone: 440 Hz, spread ~0 ({steady['tuning_frequency']}, {steady['tuning_spread_cents']})")
    check(drift["tuning_spread_cents"] is not None and drift["tuning_spread_cents"] > 30,
          f"tone rising 47 cents: large spread ({drift['tuning_spread_cents']})")

    # Loudness range and peak-to-loudness ratio: a steady tone has no range;
    # the same tone 20 dB quieter for the second half has a range of ~20 LU.
    lo = steady["loudness"]
    check(lo["lraLu"] is not None and lo["lraLu"] < 1, f"steady tone: LRA ~0 (got {lo['lraLu']})")
    check(near(lo["plrDb"], lo["truePeakDbtp"] - lo["integratedLufs"], 0.01), "steady tone: PLR = peak - loudness")
    write_wav(j("steps.wav"), 22050, 1, [v * (1 if k < 35 * 22050 else 0.1)
                                         for k, v in enumerate(tones([(440, 70)]))])
    rc, steps, _, _ = run(j("steps.wav"))
    check(near(steps["loudness"]["lraLu"], 20, 1.5), f"tone with a 20 dB step: LRA ~20 (got {steps['loudness']['lraLu']})")

    # Spectral complexity and entropy: a two-partial tone uses few frequencies,
    # noise uses all of them.
    rng = random.Random(1)
    write_wav(j("white.wav"), 22050, 1, [0.3 * rng.uniform(-1, 1) for _ in range(22050 * 10)])
    rc, white, _, _ = run(j("white.wav"))
    check(steady["spectral_complexity"] is not None and steady["spectral_complexity"] <= 4
          and white["spectral_complexity"] > 10 * steady["spectral_complexity"],
          f"spectral complexity: tone low, noise high ({steady['spectral_complexity']}, {white['spectral_complexity']})")
    check(steady["spectral_entropy"] < 5 and white["spectral_entropy"] > 8,
          f"spectral entropy: tone low, noise high ({steady['spectral_entropy']}, {white['spectral_entropy']})")

    # A loud bass below the peak range must not pull the tuning to its edge
    # bin (434.19 Hz at 44.1 kHz).
    write_wav(j("bass.wav"), 44100, 1,
              [0.6 * math.sin(2 * math.pi * 30 * k / 44100) + 0.05 * (math.sin(2 * math.pi * 440 * k / 44100)
               + 0.5 * math.sin(4 * math.pi * 440 * k / 44100)) for k in range(40 * 44100)])
    rc, bass, _, _ = run(j("bass.wav"))
    check(near(bass["tuning_frequency"], 440, 1), f"tone over a loud 30 Hz bass: 440 Hz ({bass['tuning_frequency']})")

    # True peak: a burst at fs/4, sampled 45° off its crests, has samples at
    # 0.354 (-9 dB) but crests at 0.5, so its true peak is -6 dBTP. Placed at
    # the start, the middle and the very end of the file.
    peaks = []
    for name, centre in (("tp-start.wav", 2000), ("tp-middle.wav", 200000), ("tp-end.wav", (1 << 20) - 2000)):
        burst = [0.0] * (1 << 20)
        for k in range(centre - 2000, centre + 2000):
            burst[k] = 0.5 * math.sin(math.pi / 2 * k + math.pi / 4)  # fs/4 at 45°: inter-sample peaks
        write_wav(j(name), 48000, 1, burst)
        rc, out, _, _ = run(j(name))
        peaks.append(out["loudness"]["truePeakDbtp"])
    check(all(near(p, -6.0, 0.2) for p in peaks), f"true peak of inter-sample crests: -6 dBTP ({peaks})")

    # Version.
    p = subprocess.run([BINARY, "--version"], capture_output=True, text=True)
    lines = p.stdout.splitlines()
    check(p.returncode == 0 and len(lines) >= 3 and re.fullmatch(r"folksentia \d+\.\d+\.\d+(\+g[0-9a-f]+(\.dirty)?)?", lines[0])
          and re.fullmatch(r"built (\d{4}-\d\d-\d\d|unknown)", lines[1]) and lines[2].startswith("Essentia "),
          f"--version: version, build date, Essentia ({lines[:2]})")

    # Fingerprint, when Essentia has Chromaprint.
    rc, out, _, err = run("--fingerprint", j("clicks.wav"), j("silence.wav"))
    if rc == 2 and "Chromaprint" in err:
        print("skip fingerprint: Essentia built without Chromaprint")
    else:
        fp = out[0]["fingerprint"]
        check(rc == 0 and fp is not None and fp["algorithm"] == "chromaprint" and fp["version"] == 2,
              "fingerprint: present for clicks")
        check(out[1]["fingerprint"] is None, "fingerprint: null for silence")

    print(f"\n{len(failures)} failure(s)" if failures else "\nall passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
