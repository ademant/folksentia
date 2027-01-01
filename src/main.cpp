// folksentia -- audio feature extractor built on Essentia.
//
// Usage: folksentia [options] FILE...
// Prints one JSON object per file (JSON array if several files).
// The JSON layout is documented in README.md (schema version 2).

#include <essentia/algorithmfactory.h>
#include <essentia/essentia.h>
#include <essentia/essentiamath.h>

#include <chromaprint.h>

#include "version.h"  // generated: FOLKSENTIA_VERSION_INFO

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace essentia;
using essentia::standard::Algorithm;
using essentia::standard::AlgorithmFactory;

namespace {

constexpr int kSchema = 2;

// Tuning is also measured per segment of this length, for its spread.
constexpr Real kTuningSegmentSec = 30;

// Keys weaker than this are reported as unknown. Reliable keys on folk
// recordings came out at 0.85-0.95; a cappella singing drifting by a quarter
// tone gave 0.54 (see README).
constexpr Real kMinKeyStrength = 0.6;

// Sample rate RhythmExtractor2013 is designed for.
constexpr Real kRhythmRate = 44100;
// Noise floor: this percentile of the momentary loudness above the minimum.
constexpr Real kNoiseFloorPercentile = 2, kNoiseFloorMinLufs = -120;
// --silence-threshold auto: noise floor + margin, or integrated - below, but
// at least maxLu under the integrated loudness.
constexpr Real kAutoSilenceNoiseMarginDb = 6, kAutoSilenceBelowLu = 40, kAutoSilenceMaxLu = 20;

// Fingerprint the first kFingerprintSeconds of audio, like fpcalc's default.
// Fixed so that fingerprints from different runs compare.
constexpr Real kFingerprintSeconds = 120;

// Essentia's Chromaprinter uses CHROMAPRINT_ALGORITHM_DEFAULT. Chromaprint
// names that algorithm TEST2; it is the one fpcalc and AcoustID use, and we
// report it as version 2. Fingerprints from other algorithms don't compare.
static_assert(CHROMAPRINT_ALGORITHM_DEFAULT == CHROMAPRINT_ALGORITHM_TEST2,
              "libchromaprint default algorithm changed; update fingerprint version");
constexpr int kFingerprintVersion = 2;

struct Options {
  Real sampleRate = 44100.;
  Real silenceThresholdDb = -100;  // frame power below this is silence
  bool silenceAuto = false;        // --silence-threshold auto: relative to the track
  std::string rhythmMethod = "multifeature";
  bool beats = false;
  bool downbeats = false;
  int waveformBins = 0;  // 0 = no waveform
  bool fingerprint = false;
  bool array = false;  // always print a JSON array
  int meter = 0;       // beats per bar for downbeats; 0: from the measured bar
  bool onsets = false;
  std::vector<std::string> files;
};

// Note onsets (measureOnsets): times in seconds, strength of the onset
// function at each.
struct Onsets { std::vector<Real> times, strengths; };

// Pulse, bar and accents from the onset envelope (measureRhythm).
struct Rhythm {
  Real pulseSec = 0, barSec = 0, barScore = 0;
  int barPulses = 0;
  struct Alternative { int pulses; Real sec, score; };
  std::vector<Alternative> alternatives;
  std::vector<Real> accentEnergy, accentBass;  // per pulse of the bar, 0..1
  // Uneven grouping of the bar's pulses into beats (measureGrouping), first
  // part starting on the first accent pulse; unset when not clear.
  std::vector<int> grouping;
  Real groupingScore = 0;
  struct Point { Real startSec, barsPerMin; };
  std::vector<Point> tempoCurve;
  // Drift and slope of the bar tempo (measureRhythm), jitter of the beat
  // ticks (beatJitter); each unset when there is too little to measure.
  struct Stability { std::optional<Real> jitterPct, driftPct, slopePctPerMin; };
  Stability tempoStability;
  // Note timing against the bar grid (measureMicrotiming); unset when there
  // are too few bars or onsets.
  struct Microtiming {
    Real npvi = 0, withinBarPct = 0, acrossBarsPct = 0;
    int beatsPerBar = 0, perBeat = 0, bars = 0;
    std::vector<Real> profile;  // onset slot positions, fraction of the bar
  };
  std::optional<Microtiming> microtiming;
};

// Repeated passes of the tune and loop jump points (measureStructure, #64).
// Times in seconds, on the beat ticks.
struct Structure {
  int tuneTicks = 0;                 // one pass of the tune, in beat ticks
  Real tuneSec = 0;
  std::optional<Real> tuneBars;      // tune / rhythm.barSec, when rhythm is known
  std::optional<int> tunePulses;     // tune / rhythm.pulseSec, when rhythm is known
  Real introEnd = 0, outroStart = 0; // intro [0, introEnd), outro [outroStart, end)
  struct Pass { char label; Real start, end, confidence; };
  std::vector<Pass> passes;
  struct Jump { Real from, to, score; };
  std::vector<Jump> jumps;
};

struct Features {
  Real duration = 0;
  // Tempo, key and tuning are unset when they could not be measured (digital
  // silence, no tempo found, no frame for the tuning estimate).
  std::optional<Real> bpm, bpmConfidence;
  std::vector<Real> ticks;
  std::string key, scale;
  std::optional<Real> keyStrength;
  std::optional<Real> tuningFrequency, tuningCents;
  // Spread of the tuning across segments (cents); unset with fewer than two.
  std::optional<Real> tuningSpreadCents;
  Real replayGain = 0, loudness = 0, dynamicComplexity = 0;

  // Median spectral complexity (peaks per frame) and spectral entropy (bits)
  // over the non-silent frames; unset for digital silence.
  std::optional<Real> spectralComplexity, spectralEntropy;

  // Silence at start and end; unset when the file has no non-silent frame.
  std::optional<Real> leadMs, tailMs;

  // EBU R128 integrated loudness and true peak (dBTP, max over channels).
  std::optional<Real> integratedLufs, truePeakDbtp;
  // Loudness range (EBU Tech 3342), peak-to-loudness ratio, and the noise
  // floor (low percentile of the momentary loudness); unset for silence.
  std::optional<Real> lraLu, plrDb, noiseFloorLufs;
  // Silence threshold actually used (dBFS frame power).
  Real silenceThresholdDb = -100;

  // Waveform peaks 0..255, one per bin; empty unless requested.
  std::vector<int> waveform;

  // Indexes into ticks that start a bar; unset when unknown. downbeatMeter:
  // the beats per bar (--meter, or from the measured bar, see analyse());
  // unset when unknown.
  std::optional<std::vector<int>> downbeatIndexes;
  std::optional<int> downbeatMeter;

  // Note onsets, --onsets only; unset for digital silence.
  std::optional<Onsets> onsets;

  // Chromaprint fingerprint (compressed, base64) and the seconds of audio it
  // covers; unset when not requested or when none could be computed.
  std::optional<std::string> fingerprint;
  Real fingerprintSeconds = 0;

  // Unset for silence, short files, or when no cycle can be measured.
  std::optional<Rhythm> rhythm;

  // Unset when no repeating tune is found (see measureStructure).
  std::optional<Structure> structure;
};

using AlgoPtr = std::unique_ptr<Algorithm>;

template <typename... Args>
AlgoPtr make(const std::string& name, Args&&... args) {
  return AlgoPtr(AlgorithmFactory::create(name, std::forward<Args>(args)...));
}

// Length of the valid UTF-8 sequence starting at s[i], or 0 if the bytes
// there are not valid UTF-8 (RFC 3629: no overlong forms, no surrogates,
// nothing above U+10FFFF).
size_t utf8SequenceLength(const std::string& s, size_t i) {
  const auto at = [&](size_t k) { return static_cast<unsigned char>(s[k]); };
  const unsigned char c = at(i);
  if (c < 0x80) return 1;
  size_t len;
  unsigned char lo = 0x80, hi = 0xBF;  // allowed range of the second byte
  if (c >= 0xC2 && c <= 0xDF) len = 2;
  else if (c == 0xE0) { len = 3; lo = 0xA0; }
  else if (c >= 0xE1 && c <= 0xEC) len = 3;
  else if (c == 0xED) { len = 3; hi = 0x9F; }
  else if (c >= 0xEE && c <= 0xEF) len = 3;
  else if (c == 0xF0) { len = 4; lo = 0x90; }
  else if (c >= 0xF1 && c <= 0xF3) len = 4;
  else if (c == 0xF4) { len = 4; hi = 0x8F; }
  else return 0;
  if (i + len > s.size()) return 0;
  if (at(i + 1) < lo || at(i + 1) > hi) return 0;
  for (size_t k = 2; k < len; ++k) {
    if (at(i + k) < 0x80 || at(i + k) > 0xBF) return 0;
  }
  return len;
}

bool isValidUtf8(const std::string& s) {
  for (size_t i = 0; i < s.size();) {
    const size_t len = utf8SequenceLength(s, i);
    if (len == 0) return false;
    i += len;
  }
  return true;
}

// JSON string literal. Output is always valid UTF-8: each byte that is not
// part of a valid UTF-8 sequence becomes U+FFFD.
std::string jsonString(const std::string& s) {
  std::ostringstream o;
  o << '"';
  for (size_t i = 0; i < s.size();) {
    const size_t len = utf8SequenceLength(s, i);
    if (len == 0) {
      o << "\\ufffd";  // U+FFFD REPLACEMENT CHARACTER
      ++i;
      continue;
    }
    if (len > 1) {
      o.write(s.data() + i, std::streamsize(len));
      i += len;
      continue;
    }
    const unsigned char c = static_cast<unsigned char>(s[i++]);
    switch (c) {
      case '"':  o << "\\\""; break;
      case '\\': o << "\\\\"; break;
      case '\n': o << "\\n"; break;
      case '\r': o << "\\r"; break;
      case '\t': o << "\\t"; break;
      default:
        if (c < 0x20 || c == 0x7F) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          o << buf;
        } else {
          o << c;
        }
    }
  }
  o << '"';
  return o.str();
}

std::string base64(const std::string& bytes) {
  static const char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((bytes.size() + 2) / 3 * 4);
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const size_t n = std::min<size_t>(3, bytes.size() - i);
    unsigned v = 0;
    for (size_t k = 0; k < 3; ++k) {
      v = (v << 8) | (k < n ? static_cast<unsigned char>(bytes[i + k]) : 0u);
    }
    for (size_t k = 0; k < 4; ++k) {
      out += k <= n ? kTable[(v >> (18 - 6 * k)) & 0x3F] : '=';
    }
  }
  return out;
}

// "file" member, plus "file_base64" (the exact path bytes) when the path is
// not valid UTF-8 and "file" therefore had to replace bytes with U+FFFD.
std::string jsonFileMembers(const std::string& file, const std::string& in) {
  std::string out = in + "\"file\": " + jsonString(file) + ",\n";
  if (!isValidUtf8(file)) out += in + "\"file_base64\": \"" + base64(file) + "\",\n";
  return out;
}

// JSON number, or null when the value is not finite (NaN, +-inf).
std::string jsonNum(Real v) {
  if (!std::isfinite(v)) return "null";
  std::ostringstream o;
  o << std::setprecision(6) << v;
  return o.str();
}

// Time in seconds with fixed millisecond resolution, or null when not finite.
// (Significant digits would lose resolution as times grow.)
std::string jsonSeconds(Real v) {
  if (!std::isfinite(v)) return "null";
  std::ostringstream o;
  o << std::fixed << std::setprecision(3) << v;
  return o.str();
}

std::string jsonNum(const std::optional<Real>& v) {
  return v ? jsonNum(*v) : "null";
}

// Integer, or null when unset.
std::string jsonInt(const std::optional<int>& v) {
  return v ? std::to_string(*v) : "null";
}

// Pitch class of a KeyExtractor key name: C = 0 ... B = 11.
std::optional<int> keyPitch(const std::string& key) {
  static const std::pair<const char*, int> names[] = {
    {"C", 0}, {"C#", 1}, {"Db", 1}, {"D", 2}, {"D#", 3}, {"Eb", 3}, {"E", 4},
    {"F", 5}, {"F#", 6}, {"Gb", 6}, {"G", 7}, {"G#", 8}, {"Ab", 8}, {"A", 9},
    {"A#", 10}, {"Bb", 10}, {"B", 11}};
  for (const auto& [name, pitch] : names) {
    if (key == name) return pitch;
  }
  return std::nullopt;
}

// Mode of a KeyExtractor scale name: major = 0, minor = 1.
std::optional<int> keyMode(const std::string& scale) {
  if (scale == "major") return 0;
  if (scale == "minor") return 1;
  return std::nullopt;
}

// Start of the first and end of the last non-silent 512-sample frame (frames
// advance by 256 samples). A frame is silent when its mean power is below
// `cutoff`. Unset when every frame is silent.
std::optional<std::pair<size_t, size_t>> soundSpan(const std::vector<Real>& audio, Real cutoff) {
  const size_t frame = 512, hop = 256, n = audio.size();
  std::optional<std::pair<size_t, size_t>> span;
  for (size_t s = 0; s < n; s += hop) {
    const size_t e = std::min(n, s + frame);
    Real energy = 0;
    for (size_t k = s; k < e; ++k) energy += audio[k] * audio[k];
    if (energy / Real(e - s) < cutoff) continue;
    if (!span) span.emplace(s, e);
    span->second = e;
  }
  return span;
}

// Digital silence: no frame above Essentia's silence cutoff (as isSilent()).
bool isDigitalSilence(const std::vector<Real>& audio) {
  return !soundSpan(audio, SILENCE_CUTOFF);
}

// Silence at start and end: time before the first and after the last frame
// whose mean power is at least `thresholdDb` dBFS.
void measureSilence(const std::vector<Real>& audio, Real sr, Real thresholdDb, Features& f) {
  const auto span = soundSpan(audio, Real(std::pow(10., thresholdDb / 10.)));
  if (!span) return;  // all silent: unknown
  f.leadMs = Real(span->first) / sr * 1000.;
  f.tailMs = Real(audio.size() - span->second) / sr * 1000.;
}

// How many frequencies the sound uses: per frame, the number of spectral peaks
// (SpectralComplexity) and the Shannon entropy of the magnitude spectrum
// (Entropy, bits); the medians over the non-silent frames. Frame settings as
// in Essentia's MusicExtractor, so the values compare with its lowlevel
// spectral_complexity and spectral_entropy.
void measureSpectrum(const std::vector<Real>& audio, Real sr, Features& f);

// Spread of the segments' tuning around `overall`, in cents: 10th to 90th
// percentile. Tuning repeats every semitone, so each segment's deviation is
// wrapped into [-50, 50) cents. Unset with fewer than two segments.
std::optional<Real> tuningSpread(const std::vector<Real>& segments, Real overall) {
  if (segments.size() < 2 || !(overall > 0)) return std::nullopt;
  std::vector<Real> cents;
  for (Real hz : segments) {
    Real c = 1200 * std::log2(hz / overall);
    c -= 100 * std::floor((c + 50) / 100);
    cents.push_back(c);
  }
  std::sort(cents.begin(), cents.end());
  const auto at = [&](Real q) {  // linear interpolation between ranks
    const Real r = q * Real(cents.size() - 1);
    const size_t i = size_t(r);
    return i + 1 < cents.size() ? cents[i] + (r - Real(i)) * (cents[i + 1] - cents[i]) : cents[i];
  };
  return at(0.9) - at(0.1);
}

// `signal` resampled from rate `from` to rate `to`, with libsamplerate's
// fastest sinc converter (quality 2): its passband reaches about 80 % of the
// output Nyquist frequency (17.6 kHz at 44.1 kHz), above anything measured
// here, and it takes about a quarter of the time of Essentia's default
// (quality 1, medium sinc), which was the slowest stage of a run (#52).
// Loudness and true peak are measured before resampling.
constexpr int kResampleQuality = 2;

std::vector<Real> resample(std::vector<Real> signal, Real from, Real to) {
  if (from == to) return signal;
  std::vector<Real> out;
  auto rs = make("Resample", "inputSampleRate", from, "outputSampleRate", to, "quality", kResampleQuality);
  rs->input("signal").set(signal);
  rs->output("signal").set(out);
  rs->compute();
  return out;
}

// EBU R128 integrated loudness and true peak of the stereo signal at the
// file's own sample rate.
void measureLoudness(const std::vector<StereoSample>& stereo, Real rate, Features& f) {
  {
    auto ebu = make("LoudnessEBUR128", "sampleRate", rate);
    std::vector<Real> momentary, shortTerm;
    Real loudnessRange = 0;
    ebu->input("signal").set(stereo);
    ebu->output("momentaryLoudness").set(momentary);
    ebu->output("shortTermLoudness").set(shortTerm);
    ebu->output("integratedLoudness").set(f.integratedLufs.emplace());
    ebu->output("loudnessRange").set(loudnessRange);
    ebu->compute();
    // Nothing passed the -70 LUFS absolute gate (e.g. digital silence): Essentia
    // reports the gate itself, but BS.1770 integrated loudness is undefined.
    if (*f.integratedLufs <= -70) f.integratedLufs.reset();
    if (f.integratedLufs) f.lraLu = loudnessRange;

    // Noise floor: the 2nd percentile of the momentary loudness (400 ms
    // blocks, 100 ms apart), leaving out digital silence (Essentia reports
    // about -300 LUFS for it).
    std::vector<Real> blocks;
    for (Real m : momentary) if (m > kNoiseFloorMinLufs) blocks.push_back(m);
    if (f.integratedLufs && !blocks.empty()) {
      const size_t k = size_t(kNoiseFloorPercentile / 100 * Real(blocks.size() - 1));
      std::nth_element(blocks.begin(), blocks.begin() + k, blocks.end());
      f.noiseFloorLufs = blocks[k];
    }
  }

  // True peak as ITU-R BS.1770-4 Annex 2 measures it: 4x oversampling by a
  // polyphase FIR interpolator, here a Hann-windowed sinc of 49 taps as in
  // libebur128, then the largest absolute sample. It streams over the input
  // and holds no oversampled copy; Essentia's TruePeakDetector runs a general
  // sinc resampler instead and took most of the analysis time.
  constexpr int kOversampling = 4, kTaps = 49;
  constexpr int kPerPhase = (kTaps + kOversampling - 1) / kOversampling;
  static const auto kPhases = [] {
    std::array<std::array<double, kPerPhase>, kOversampling> h{};
    for (int j = 0; j < kTaps; ++j) {
      const double m = j - (kTaps - 1) / 2.0, x = m * M_PI / kOversampling;
      const double sinc = std::abs(m) < 1e-9 ? 1.0 : std::sin(x) / x;
      h[j % kOversampling][j / kOversampling] = sinc * 0.5 * (1 - std::cos(2 * M_PI * j / (kTaps - 1)));
    }
    return h;
  }();
  const size_t n = stereo.size();
  double peak = 0;
  for (int c = 0; c < 2; ++c) {
    std::array<double, kPerPhase> z{};  // the last kPerPhase samples, newest first
    for (size_t i = 0; i < n + kPerPhase; ++i) {  // and run the filter out past the end
      std::copy_backward(z.begin(), z.end() - 1, z.end());
      z[0] = i < n ? (c ? stereo[i].second : stereo[i].first) : 0;
      for (const auto& h : kPhases) {
        double y = 0;
        for (int k = 0; k < kPerPhase; ++k) y += h[k] * z[k];
        peak = std::max(peak, std::abs(y));
      }
    }
  }
  if (peak > 0) f.truePeakDbtp = 20. * std::log10(peak);
  else f.truePeakDbtp.reset();  // digital silence: unknown
  if (f.truePeakDbtp && f.integratedLufs) f.plrDb = *f.truePeakDbtp - *f.integratedLufs;
}

// Silence threshold relative to the track (--silence-threshold auto): frames
// near the noise floor, or far below the track's loudness, are silence, but
// never frames within kAutoSilenceMaxLu of the integrated loudness. Loudness
// sums both channels and is K-weighted; the frame power is of the mono mix,
// so the threshold is moved by 3 dB (two channels) and 0.691 dB (BS.1770
// offset). Falls back to `fallbackDb` when the loudness is unknown.
Real autoSilenceThreshold(const Features& f, Real fallbackDb) {
  if (!f.integratedLufs || !f.noiseFloorLufs) return fallbackDb;
  const Real I = *f.integratedLufs;
  const Real lufs = std::min(std::max(*f.noiseFloorLufs + kAutoSilenceNoiseMarginDb, I - kAutoSilenceBelowLu),
                             I - kAutoSilenceMaxLu);
  return std::clamp(lufs + Real(0.691) - Real(3.01), Real(-150), Real(0));
}

// Peak per bin, 0..255, normalised to the loudest bin.
std::vector<int> measureWaveform(const std::vector<Real>& audio, int bins) {
  const size_t n = audio.size();
  std::vector<Real> peak(bins, 0.);
  Real top = 0;
  for (int b = 0; b < bins; ++b) {
    const size_t s = size_t(b) * n / bins;
    size_t e = size_t(b + 1) * n / bins;
    if (e <= s) e = s + 1;
    for (size_t i = s; i < e && i < n; ++i) peak[b] = std::max(peak[b], std::abs(audio[i]));
    top = std::max(top, peak[b]);
  }
  std::vector<int> out(bins, 0);
  if (top <= 0) return out;
  for (int b = 0; b < bins; ++b) {
    out[b] = std::clamp(int(std::lround(peak[b] / top * 255.)), 0, 255);
  }
  return out;
}

// Chromaprint fingerprint of the first kFingerprintSeconds. Unset when
// Chromaprint gives no fingerprint (e.g. a file only a few seconds long); the
// caller skips digital silence.
void measureFingerprint(const std::vector<Real>& audio, Real sr, Features& f) {
  const size_t n = std::min(audio.size(), size_t(kFingerprintSeconds * sr));
  // Chromaprinter casts samples * 2^15 to int16 without clamping, so clip to
  // the int16 range first (decoded lossy audio can exceed full scale).
  const Real top = Real(32767) / Real(32768);
  std::vector<Real> clip(audio.begin(), audio.begin() + n);
  for (Real& v : clip) v = std::clamp(v, Real(-1), top);
  try {
    std::string fp;
    auto cp = make("Chromaprinter", "sampleRate", sr, "maxLength", 0.);
    cp->input("signal").set(clip);
    cp->output("fingerprint").set(fp);
    cp->compute();
    // A too-short signal gives a header with no items ("AQAAAA"): treat as
    // none. Decoding also confirms the algorithm actually used.
    uint32_t* items = nullptr;
    int size = 0, algorithm = -1;
    if (!chromaprint_decode_fingerprint(fp.data(), int(fp.size()), &items, &size, &algorithm, 1)) return;
    chromaprint_dealloc(items);
    if (size <= 0 || algorithm != CHROMAPRINT_ALGORITHM_TEST2) return;
    f.fingerprint = fp;
    f.fingerprintSeconds = Real(n) / sr;
  } catch (const std::exception&) {
    // no fingerprint: reported as null, the rest of the analysis stands
  }
}

// Bar starts from the beat ticks. Each beat is scored by the energy of the
// bass (below 150 Hz) just after it. For each candidate number of beats per
// bar, each of its possible bar phases is scored by how much louder its beats
// are than the others; the loudest phase wins if it is clearly louder. The
// first candidate is preferred; a later one (e.g. twice the measured bar) is
// taken only when its contrast is kDownbeatPreferGain higher. When the bass
// gives no clear phase and note onsets are given, the same is tried with the
// strongest onset within kDownbeatOnsetSec of each beat. Returns nothing when
// there is no clear phase; `used` is the number of beats per bar chosen (the
// first candidate when none is clear).
constexpr Real kDownbeatOnsetSec = 0.05, kDownbeatMinContrast = 1.2, kDownbeatPreferGain = 1.25;

struct Phase { int phase; Real contrast; };

std::optional<Phase> clearPhase(const std::vector<Real>& accent, int meter) {
  Real bestContrast = 0;
  int bestPhase = -1;
  for (int p = 0; p < meter; ++p) {
    Real sumIn = 0, sumOut = 0;
    size_t nIn = 0, nOut = 0;
    for (size_t i = 0; i < accent.size(); ++i) {
      if (int(i % meter) == p) { sumIn += accent[i]; ++nIn; }
      else { sumOut += accent[i]; ++nOut; }
    }
    if (nIn == 0 || nOut == 0) continue;
    const Real meanIn = sumIn / nIn, meanOut = sumOut / nOut;
    const Real contrast = meanOut > 0 ? meanIn / meanOut : (meanIn > 0 ? 1e9 : 0);
    if (contrast > bestContrast) { bestContrast = contrast; bestPhase = p; }
  }
  if (bestPhase < 0 || bestContrast < kDownbeatMinContrast) return std::nullopt;
  return Phase{bestPhase, bestContrast};
}

// The clear phase over the candidate meters (see measureDownbeats).
std::optional<std::pair<int, int>> bestMeter(const std::vector<Real>& accent, const std::vector<int>& meters) {
  std::optional<std::pair<int, int>> best;  // meter, phase
  Real bestContrast = 0;
  for (size_t k = 0; k < meters.size(); ++k) {
    if (accent.size() < size_t(2 * meters[k])) continue;
    const auto p = clearPhase(accent, meters[k]);
    if (!p) continue;
    if (!best || p->contrast >= kDownbeatPreferGain * bestContrast) {
      best = std::make_pair(meters[k], p->phase);
      bestContrast = p->contrast;
    }
  }
  return best;
}

std::optional<std::vector<int>> measureDownbeats(const std::vector<Real>& audio,
                                                 const std::vector<Real>& ticks, Real sr,
                                                 const std::vector<int>& meters, const Onsets* onsets,
                                                 int& used) {
  used = meters.front();
  if (ticks.size() < size_t(2 * meters.front()) || audio.empty()) return std::nullopt;

  std::vector<Real> bass;
  {
    auto lp = make("LowPass", "sampleRate", sr, "cutoffFrequency", 150.0);
    lp->input("signal").set(audio);
    lp->output("signal").set(bass);
    lp->compute();
  }

  // Window after each beat: half the interval to the next beat (or the
  // previous interval for the last beat).
  std::vector<Real> accent(ticks.size(), 0.);
  for (size_t i = 0; i < ticks.size(); ++i) {
    Real interval;
    if (i + 1 < ticks.size()) interval = ticks[i + 1] - ticks[i];
    else interval = ticks[i] - ticks[i - 1];
    if (!(interval > 0)) return std::nullopt;

    const size_t s = size_t(std::max<Real>(0, std::round(ticks[i] * sr)));
    const size_t e = std::min(bass.size(), size_t(std::round((ticks[i] + 0.5 * interval) * sr)));
    if (e <= s) continue;
    Real energy = 0;
    for (size_t k = s; k < e; ++k) energy += bass[k] * bass[k];
    accent[i] = energy / Real(e - s);
  }

  auto phase = bestMeter(accent, meters);
  if (!phase && onsets && !onsets->times.empty()) {
    std::vector<Real> strength(ticks.size(), 0.);
    for (size_t i = 0; i < ticks.size(); ++i) {
      auto j = std::lower_bound(onsets->times.begin(), onsets->times.end(), ticks[i] - kDownbeatOnsetSec);
      for (; j != onsets->times.end() && *j <= ticks[i] + kDownbeatOnsetSec; ++j)
        strength[i] = std::max(strength[i], onsets->strengths[size_t(j - onsets->times.begin())]);
    }
    phase = bestMeter(strength, meters);
  }
  if (!phase) return std::nullopt;

  used = phase->first;
  std::vector<int> out;
  for (size_t i = size_t(phase->second); i < ticks.size(); i += size_t(used)) out.push_back(int(i));
  return out;
}

// ---- Rhythm: pulse, bar, accents and tempo curve (README, "rhythm") --------

// Grouping of the bar (README, "grouping"). Candidates for a bar of n pulses
// (kGroupingMinPulses..kGroupingMaxPulses): the uneven groupings into beats
// of 2 and 3 pulses (3+2, 3+3+2, 3+3+2+3, ...) and of one beat of 4 with one
// other (4+2, 4+3); against them the even ones (2+2+2, 3+3, 4+4, ...). Each
// candidate, at each rotation, is scored by the correlation of its beat starts
// (1 at a beat start, 0 elsewhere) with an accent profile. The best uneven
// candidate on the whole-track profile is reported when it beats the best
// even one by kGroupingMinMargin there and is also the best candidate, at the
// same rotation, in at least kGroupingMinWindows of the 30 s windows.
constexpr int kGroupingMinPulses = 5, kGroupingMaxPulses = 12;
constexpr Real kGroupingMinMargin = 0.1, kGroupingMinWindows = 0.5, kGroupingMinContrast = 1.2;

struct GroupingCandidate { std::vector<int> parts; bool even; };

std::vector<GroupingCandidate> groupingCandidates(int n) {
  std::vector<GroupingCandidate> out;
  std::set<std::vector<int>> seen;  // canonical rotation
  auto add = [&](const std::vector<int>& g) {
    std::vector<int> key = g;
    for (size_t r = 1; r < g.size(); ++r) {
      std::vector<int> rot(g.begin() + r, g.end());
      rot.insert(rot.end(), g.begin(), g.begin() + r);
      key = std::min(key, rot);
    }
    if (!seen.insert(key).second) return;
    const bool even = std::all_of(g.begin(), g.end(), [&](int x) { return x == g[0]; });
    out.push_back({g, even});
  };
  std::vector<int> acc;
  std::function<void(int)> rec = [&](int left) {
    if (left == 0) { if (acc.size() >= 2) add(acc); return; }
    for (int part : {2, 3})
      if (part <= left) { acc.push_back(part); rec(left - part); acc.pop_back(); }
  };
  rec(n);
  for (int other : {2, 3})
    if (n == 4 + other) add({4, other});
  for (int k : {2, 3, 4, 6})
    if (n % k == 0 && n / k >= 2) add(std::vector<int>(n / k, k));
  return out;
}

// Correlation of profile p with the beat starts of `parts` rotated by `rot`.
Real groupingCorrelation(const std::vector<Real>& p, const std::vector<int>& parts, int rot) {
  const int n = int(p.size());
  std::vector<Real> ind(n, 0);
  for (int pos = rot, k = 0; k < int(parts.size()); pos += parts[k++]) ind[pos % n] = 1;
  Real mp = 0, mi = 0;
  for (int j = 0; j < n; ++j) { mp += p[j] / n; mi += ind[j] / n; }
  Real num = 0, dp = 0, di = 0;
  for (int j = 0; j < n; ++j) {
    num += (p[j] - mp) * (ind[j] - mi);
    dp += (p[j] - mp) * (p[j] - mp);
    di += (ind[j] - mi) * (ind[j] - mi);
  }
  return dp > 0 && di > 0 ? num / std::sqrt(dp * di) : 0;
}

// Sets r.grouping and r.groupingScore from the aligned per-window accent
// profiles (energy + bass per pulse, first pulse = r.accentEnergy's first).
void measureGrouping(const std::vector<std::vector<Real>>& windows, Rhythm& r) {
  const int n = r.barPulses;
  if (n < kGroupingMinPulses || n > kGroupingMaxPulses || windows.empty()) return;
  const auto cands = groupingCandidates(n);
  std::vector<Real> whole(n, 0);
  for (const auto& w : windows)
    for (int j = 0; j < n; ++j) whole[j] += w[j];

  // Best (candidate, rotation) on a profile; best even score.
  struct Best { int cand = -1, rot = 0; Real score = -2, even = -2; };
  auto best = [&](const std::vector<Real>& p, bool unevenOnly) {
    Best b;
    for (size_t c = 0; c < cands.size(); ++c)
      for (int rot = 0; rot < n; ++rot) {
        const Real s = groupingCorrelation(p, cands[c].parts, rot);
        if (cands[c].even) b.even = std::max(b.even, s);
        if ((!unevenOnly || !cands[c].even) && s > b.score) { b.score = s; b.cand = int(c); b.rot = rot; }
      }
    return b;
  };
  const Best top = best(whole, true);
  if (top.cand < 0) return;
  const Real margin = top.score - std::max(top.even, Real(0));
  int agree = 0;
  for (const auto& w : windows) {
    const Best b = best(w, false);
    // The same beat starts: same candidate at the same rotation, or a
    // rotation that is the same set of starts.
    if (b.cand >= 0 && !cands[b.cand].even &&
        std::abs(groupingCorrelation(w, cands[top.cand].parts, top.rot) - b.score) < 1e-9)
      ++agree;
  }
  const Real share = Real(agree) / windows.size();
  // Contrast: mean accent at the beat starts over the mean elsewhere.
  std::vector<int> starts;
  const auto& parts = cands[top.cand].parts;
  for (int pos = top.rot, k = 0; k < int(parts.size()); pos += parts[k++]) starts.push_back(pos % n);
  Real in = 0, out = 0;
  for (int j = 0; j < n; ++j)
    (std::find(starts.begin(), starts.end(), j) != starts.end() ? in : out) += whole[j];
  in /= Real(starts.size());
  out /= Real(n - int(starts.size()));
  const Real contrast = out > 0 ? in / out : 0;
  if (std::getenv("FOLKSENTIA_DEBUG_GROUPING")) {
    std::cerr << "grouping n=" << n << " parts=";
    for (int x : cands[top.cand].parts) std::cerr << x << ",";
    std::cerr << " score=" << top.score << " even=" << top.even << " windows=" << share << " contrast=" << contrast << "\n";
  }
  if (margin < kGroupingMinMargin || share < kGroupingMinWindows || contrast < kGroupingMinContrast) return;

  // Parts starting at the first beat start at or after pulse 0.
  std::sort(starts.begin(), starts.end());
  for (size_t k = 0; k < starts.size(); ++k)
    r.grouping.push_back((k + 1 < starts.size() ? starts[k + 1] : starts[0] + n) - starts[k]);
  r.groupingScore = share;
}
//
// Computed from a spectral-flux onset envelope rather than from the beat
// tracker, whose beats land on different note values from tune to tune. The
// pulse is the period whose multiples best match the envelope's
// autocorrelation; the bar is the cycle of pulses with the most structure
// that repeats from cycle to cycle and is not explained by a shorter cycle,
// or, when no cycle stands out, the cycle with the strongest autocorrelation.

constexpr Real kRhythmWindowSec = 30;       // bars are measured per window
constexpr Real kRhythmMinSec = 10;          // shorter files get no rhythm
constexpr Real kPulseMinSec = 0.10, kPulseMaxSec = 0.60, kPulseStepSec = 0.002;
constexpr Real kPulseSpanSec = 3.0;         // pulse multiples scored up to here
constexpr Real kBarMinSec = 0.8, kBarMaxSec = 4.5;
constexpr int kMaxBarPulses = 16;
constexpr Real kBassHz = 150;
constexpr Real kPrimaryMargin = 2;          // structure score lead over the runner-up and noise
constexpr Real kPrimaryMinAc = 0.4;         // and its autocorrelation vs. the best cycle's

struct Envelopes {
  Real rate = 0;                       // frames per second
  std::vector<Real> onsets, energy, bass;
};

// Onset (log spectral flux, local mean removed), energy and bass energy per
// frame of about 93 ms, hop 1/8 frame.
Envelopes rhythmEnvelopes(const std::vector<Real>& audio, Real sr) {
  const int frameSize = 1 << int(std::lround(std::log2(0.0929 * sr)));
  const int hop = frameSize / 8;
  Envelopes e;
  e.rate = sr / hop;
  auto window = make("Windowing", "type", "hann", "normalized", false, "zeroPhase", false);
  auto spectrum = make("Spectrum", "size", frameSize);
  std::vector<Real> frame(frameSize), windowed, spec, logPrev, logCur;
  window->input("frame").set(frame);
  window->output("frame").set(windowed);
  spectrum->input("frame").set(windowed);
  spectrum->output("spectrum").set(spec);
  const size_t bassBins = size_t(std::ceil(kBassHz * frameSize / sr));
  for (size_t s = 0; s + frameSize <= audio.size(); s += hop) {
    std::copy(audio.begin() + s, audio.begin() + s + frameSize, frame.begin());
    window->compute();
    spectrum->compute();
    logCur.resize(spec.size());
    Real energy = 0, bass = 0;
    for (size_t k = 0; k < spec.size(); ++k) {
      logCur[k] = std::log1p(100 * spec[k]);
      const Real power = spec[k] * spec[k];
      energy += power;
      if (k < bassBins) bass += power;
    }
    if (!logPrev.empty()) {
      Real flux = 0;
      for (size_t k = 0; k < logCur.size(); ++k) flux += std::max(Real(0), logCur[k] - logPrev[k]);
      e.onsets.push_back(flux);
      e.energy.push_back(energy);
      e.bass.push_back(bass);
    }
    std::swap(logPrev, logCur);
  }
  // Subtract the local mean (32 frames, offsets -16..+15) and keep the rises.
  const std::vector<Real> raw = e.onsets;
  const long n = long(raw.size());
  for (long i = 0; i < n; ++i) {
    Real sum = 0;
    for (long j = std::max(0L, i - 16); j <= std::min(n - 1, i + 15); ++j) sum += raw[j];
    e.onsets[i] = std::max(Real(0), raw[i] - sum / 32);
  }
  return e;
}

// Normalised autocorrelation of f[from, to) for lags 0..maxLag.
std::vector<Real> autocorrelation(const std::vector<Real>& f, size_t from, size_t to, size_t maxLag) {
  const size_t n = to - from;
  double mean = 0;
  for (size_t i = from; i < to; ++i) mean += f[i];
  mean /= double(std::max<size_t>(n, 1));
  std::vector<double> d(n);
  for (size_t i = 0; i < n; ++i) d[i] = f[from + i] - mean;
  std::vector<Real> a(std::min(maxLag + 1, n), 0);
  for (size_t lag = 0; lag < a.size(); ++lag) {
    double s = 0;
    for (size_t i = 0; i + lag < n; ++i) s += d[i] * d[i + lag];
    a[lag] = Real(s);
  }
  if (!a.empty() && a[0] > 0) {
    const Real a0 = a[0];
    for (Real& v : a) v /= a0;
  }
  return a;
}

// Largest value of a within `radius` lags of lag i.
Real peakNear(const std::vector<Real>& a, long i, long radius) {
  Real best = -1;
  for (long j = std::max(0L, i - radius); j <= std::min(long(a.size()) - 1, i + radius); ++j) best = std::max(best, a[j]);
  return best;
}

// Mean autocorrelation at the multiples of period p up to kPulseSpanSec.
Real pulseScore(const std::vector<Real>& a, Real p, Real rate) {
  const int count = int(kPulseSpanSec / p);
  Real sum = 0;
  for (int k = 1; k <= count; ++k) sum += peakNear(a, std::lround(k * p * rate), 1);
  return count > 0 ? sum / count : 0;
}

// The autocorrelation peak within t*(1 +- rel), in seconds, interpolated.
Real refinePeriod(const std::vector<Real>& a, Real t, Real rel, Real rate) {
  const long lo = long(t * (1 - rel) * rate);
  const long hi = std::min(long(a.size()), long(t * (1 + rel) * rate) + 1);
  if (lo < 0 || lo >= hi) return t;
  long i = lo;
  for (long j = lo; j < hi; ++j) if (a[j] > a[i]) i = j;
  // Parabolic interpolation, only at a real local maximum (not at the edge of
  // the search range), by at most half a frame.
  Real offset = 0;
  if (i > 0 && i + 1 < long(a.size()) && a[i] >= a[i - 1] && a[i] >= a[i + 1]) {
    const Real denom = a[i - 1] - 2 * a[i] + a[i + 1];
    if (denom < 0) offset = std::clamp((a[i - 1] - a[i + 1]) / (2 * denom), Real(-0.5), Real(0.5));
  }
  return (Real(i) + offset) / rate;
}

// Frame ranges of the analysis windows: whole windows, plus the last
// kRhythmWindowSec when the remainder is at least half a window.
struct RhythmWindow { size_t from, to; Real startSec; };
std::vector<RhythmWindow> rhythmWindows(size_t frames, Real rate) {
  const Real secs = frames / rate;
  if (secs < kRhythmWindowSec) return {{0, frames, 0}};
  std::vector<RhythmWindow> out;
  const int whole = int(secs / kRhythmWindowSec);
  for (int w = 0; w < whole; ++w)
    out.push_back({size_t(w * kRhythmWindowSec * rate), size_t((w + 1) * kRhythmWindowSec * rate),
                   w * kRhythmWindowSec});
  if (secs - whole * kRhythmWindowSec >= kRhythmWindowSec / 2)
    out.push_back({size_t((secs - kRhythmWindowSec) * rate), frames, secs - kRhythmWindowSec});
  return out;
}

// Mean of f per pulse of a cycle of `pulses` pulses lasting T seconds, over
// frames [from, to); `parity` 0 or 1 keeps only even or odd cycles, -1 all.
// Empty when a pulse has no frame.
std::vector<Real> foldCycle(const std::vector<Real>& f, size_t from, size_t to, Real rate, Real T,
                            int pulses, int parity) {
  if (!(T > 0) || pulses < 1) return {};
  std::vector<Real> sum(pulses, 0);
  std::vector<int> count(pulses, 0);
  for (size_t i = from; i < to; ++i) {
    const Real t = (i - from) / rate;
    if (parity >= 0 && long(t / T) % 2 != parity) continue;
    const int k = int(t / T * pulses) % pulses;
    sum[k] += f[i];
    ++count[k];
  }
  for (int k = 0; k < pulses; ++k) {
    if (count[k] == 0) return {};
    sum[k] /= count[k];
  }
  return sum;
}

// Structure of a cycle that repeats from one cycle to the next and is not
// periodic with a shorter cycle dividing it: the cross-spectrum of the even-
// and odd-cycle profiles over the harmonics coprime with the cycle length.
Real cycleStructure(const std::vector<Real>& even, const std::vector<Real>& odd) {
  const int n = int(even.size());
  Real meanA = 0, meanB = 0;
  for (int j = 0; j < n; ++j) { meanA += even[j]; meanB += odd[j]; }
  meanA /= n;
  meanB /= n;
  Real score = 0;
  for (int k = 1; k < n; ++k) {
    if (std::gcd(k, n) != 1) continue;
    Real ar = 0, ai = 0, br = 0, bi = 0;
    for (int j = 0; j < n; ++j) {
      const Real phase = -2 * M_PI * j * k / n;
      ar += (even[j] - meanA) * std::cos(phase);
      ai += (even[j] - meanA) * std::sin(phase);
      br += (odd[j] - meanB) * std::cos(phase);
      bi += (odd[j] - meanB) * std::sin(phase);
    }
    score += ar * br + ai * bi;  // Re(A * conj(B))
  }
  return score / (Real(n) * n);
}

Real median(std::vector<Real> v) {
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  const size_t m = v.size() / 2;
  return v.size() % 2 ? v[m] : (v[m - 1] + v[m]) / 2;
}

void measureSpectrum(const std::vector<Real>& audio, Real sr, Features& f) {
  const int frameSize = 2048, hopSize = 1024;
  auto cutter = make("FrameCutter", "frameSize", frameSize, "hopSize", hopSize,
                     "startFromZero", true);
  auto window = make("Windowing", "type", "blackmanharris62");
  auto spectrum = make("Spectrum", "size", frameSize);
  auto complexity = make("SpectralComplexity", "sampleRate", sr);
  auto entropy = make("Entropy");

  std::vector<Real> frame, windowed, spec;
  Real c = 0, e = 0;
  cutter->input("signal").set(audio);
  cutter->output("frame").set(frame);
  window->input("frame").set(frame);
  window->output("frame").set(windowed);
  spectrum->input("frame").set(windowed);
  spectrum->output("spectrum").set(spec);
  complexity->input("spectrum").set(spec);
  complexity->output("spectralComplexity").set(c);
  entropy->input("array").set(spec);
  entropy->output("entropy").set(e);

  std::vector<Real> cs, es;
  for (;;) {
    cutter->compute();
    if (frame.empty()) break;
    if (isSilent(frame)) continue;
    window->compute();
    spectrum->compute();
    complexity->compute();
    entropy->compute();
    cs.push_back(c);
    es.push_back(e);
  }
  if (cs.empty()) return;
  f.spectralComplexity = median(cs);
  f.spectralEntropy = median(es);
}

// Rotation r of each profile (roll left by r) that best matches the running
// average, starting from the first profile; two passes.
std::vector<int> alignRotations(const std::vector<std::vector<Real>>& profiles) {
  const int n = int(profiles[0].size());
  std::vector<Real> ref = profiles[0];
  std::vector<int> rot(profiles.size(), 0);
  for (int pass = 0; pass < 2; ++pass) {
    Real refMean = 0;
    for (Real v : ref) refMean += v;
    refMean /= n;
    for (size_t w = 0; w < profiles.size(); ++w) {
      Real best = -1e30;
      for (int s = 0; s < n; ++s) {
        Real dot = 0;
        for (int j = 0; j < n; ++j) dot += (profiles[w][(j + s) % n] - 1) * (ref[j] - refMean);
        if (dot > best) { best = dot; rot[w] = s; }
      }
    }
    std::fill(ref.begin(), ref.end(), 0);
    for (size_t w = 0; w < profiles.size(); ++w)
      for (int j = 0; j < n; ++j) ref[j] += profiles[w][(j + rot[w]) % n] / profiles.size();
  }
  return rot;
}

// Drift and slope of the bar tempo, from short windows (kDriftBars bars, at
// least kDriftMinSec, a quarter window apart). Per window, every pulse from
// kDriftLow to kDriftHigh times the track's pulse (steps of kDriftStep) is
// scored by how well its multiples line up with the window's autocorrelation,
// relative to the window's best. The pulse path through the windows is the
// one with the highest total score minus kDriftJumpCost per 1 % change
// between neighbouring windows (Viterbi): a lasting change, such as the next
// tune of a suite, wins, a single noisy window does not. Each window's bar of
// the same number of pulses is then refined. Drift is the 10th to 90th
// percentile range of the windows' tempo in % of their median, slope its
// least-squares trend in % of the median per minute.
constexpr Real kDriftBars = 4, kDriftMinSec = 8, kDriftLow = 0.8, kDriftHigh = 1.25;
constexpr Real kDriftStep = 0.004, kDriftJumpCost = 0.03;
constexpr size_t kDriftMinWindows = 5;
constexpr Real kDriftMinBarScore = 0.1;  // weaker bars give no usable tempo path

void measureBarDrift(const Envelopes& e, Rhythm& r, size_t maxLag) {
  if (r.barScore < kDriftMinBarScore) return;
  const Real rate = e.rate;
  const size_t len = size_t(std::max(kDriftMinSec, kDriftBars * r.barSec) * rate);
  const size_t hop = std::max<size_t>(1, len / 4);
  if (e.onsets.size() < len) return;
  const int states = int(std::log(kDriftHigh / kDriftLow) / kDriftStep) + 1;
  const auto statePulse = [&](int j) { return r.pulseSec * kDriftLow * std::exp(j * kDriftStep); };
  std::vector<std::vector<Real>> acs;
  std::vector<Real> minutes;
  std::vector<std::vector<Real>> score;
  for (size_t from = 0; from + len <= e.onsets.size(); from += hop) {
    auto ac = autocorrelation(e.onsets, from, from + len, maxLag);
    if (ac.size() <= maxLag || !(ac[0] > 0)) continue;
    std::vector<Real> sc(states);
    for (int j = 0; j < states; ++j) sc[j] = pulseScore(ac, statePulse(j), rate);
    const Real top = *std::max_element(sc.begin(), sc.end());
    if (!(top > 0)) continue;
    for (Real& v : sc) v /= top;
    score.push_back(std::move(sc));
    acs.push_back(std::move(ac));
    minutes.push_back((Real(from) + Real(len) / 2) / rate / 60);
  }
  if (score.size() < kDriftMinWindows) return;
  // Viterbi over the pulse states.
  const Real jump = kDriftJumpCost * kDriftStep * 100;  // cost per state step
  std::vector<Real> total = score[0];
  std::vector<std::vector<int>> from(score.size(), std::vector<int>(states, 0));
  for (size_t w = 1; w < score.size(); ++w) {
    std::vector<Real> next(states);
    for (int j = 0; j < states; ++j) {
      Real best = -1e30;
      for (int k = 0; k < states; ++k) {
        const Real v = total[k] - jump * std::abs(j - k);
        if (v > best) { best = v; from[w][j] = k; }
      }
      next[j] = best + score[w][j];
    }
    total = std::move(next);
  }
  std::vector<int> path(score.size());
  path.back() = int(std::max_element(total.begin(), total.end()) - total.begin());
  for (size_t w = score.size() - 1; w > 0; --w) path[w - 1] = from[w][path[w]];
  std::vector<Real> tempo;
  for (size_t w = 0; w < score.size(); ++w) {
    const Real bar = refinePeriod(acs[w], r.barPulses * statePulse(path[w]), 0.02, rate);
    tempo.push_back(60 / bar);
  }
  if (tempo.size() < kDriftMinWindows) return;
  std::vector<Real> sorted = tempo;
  std::sort(sorted.begin(), sorted.end());
  const auto at = [&](Real q) {  // linear interpolation between ranks
    const Real x = q * Real(sorted.size() - 1);
    const size_t i = size_t(x);
    return i + 1 < sorted.size() ? sorted[i] + (x - Real(i)) * (sorted[i + 1] - sorted[i]) : sorted[i];
  };
  const Real mid = median(tempo);
  Real mt = 0, mv = 0;
  for (size_t i = 0; i < tempo.size(); ++i) { mt += minutes[i]; mv += tempo[i]; }
  mt /= Real(tempo.size());
  mv /= Real(tempo.size());
  Real sxy = 0, sxx = 0;
  for (size_t i = 0; i < tempo.size(); ++i) {
    sxy += (minutes[i] - mt) * (tempo[i] - mv);
    sxx += (minutes[i] - mt) * (minutes[i] - mt);
  }
  const auto r2 = [](Real v) { return std::round(v * 100) / 100; };
  r.tempoStability.driftPct = r2((at(0.9) - at(0.1)) / mid * 100);
  if (sxx > 0) r.tempoStability.slopePctPerMin = r2(sxy / sxx / mid * 100);
}

std::optional<Rhythm> measureRhythm(const std::vector<Real>& audio, Real sr) {
  if (audio.size() < kRhythmMinSec * sr) return std::nullopt;
  const Envelopes e = rhythmEnvelopes(audio, sr);
  const Real rate = e.rate;
  const size_t maxLag = size_t(kBarMaxSec * 1.05 * rate) + 4;
  const std::vector<Real> whole = autocorrelation(e.onsets, 0, e.onsets.size(), maxLag);
  if (whole.size() <= maxLag || !(whole[0] > 0)) return std::nullopt;

  // Pulse: the period whose multiples line up best with the autocorrelation.
  Real pulse = 0, bestScore = -1;
  for (int j = 0;; ++j) {
    const Real p = kPulseMinSec + j * kPulseStepSec;
    if (p >= kPulseMaxSec) break;
    const Real s = pulseScore(whole, p, rate);
    if (s > bestScore) { bestScore = s; pulse = p; }
  }

  // Candidate cycles of N pulses: structure score and period per window.
  const auto windows = rhythmWindows(e.onsets.size(), rate);
  std::vector<std::vector<Real>> windowAc;
  for (const auto& w : windows) windowAc.push_back(autocorrelation(e.onsets, w.from, w.to, maxLag));
  struct Candidate { int pulses; Real structure, ac; std::vector<Real> periods; };
  std::vector<Candidate> cands;
  for (int n = 2; n <= kMaxBarPulses; ++n) {
    if (n * pulse < kBarMinSec || n * pulse > kBarMaxSec) continue;
    Candidate c{n, 0, peakNear(whole, std::lround(n * pulse * rate), 2), {}};
    std::vector<Real> scores;
    for (size_t w = 0; w < windows.size(); ++w) {
      const size_t from = windows[w].from, to = windows[w].to;
      const Real p = refinePeriod(windowAc[w], pulse, 0.05, rate);
      const Real T = refinePeriod(windowAc[w], n * p, 0.03, rate);
      c.periods.push_back(T);
      Real mean = 0;
      for (size_t i = from; i < to; ++i) mean += e.onsets[i];
      mean /= Real(to - from);
      const auto even = foldCycle(e.onsets, from, to, rate, T, n, 0);
      const auto odd = foldCycle(e.onsets, from, to, rate, T, n, 1);
      if (even.empty() || odd.empty() || !(mean > 0)) continue;
      scores.push_back(cycleStructure(even, odd) / (mean * mean));
    }
    if (scores.empty()) continue;
    c.structure = median(scores);
    cands.push_back(std::move(c));
  }
  if (cands.empty()) return std::nullopt;

  // The bar: the cycle with clearly the most structure of its own, provided it
  // also recurs (autocorrelation), else the cycle with the strongest
  // autocorrelation.
  std::vector<size_t> byStructure(cands.size());
  for (size_t i = 0; i < cands.size(); ++i) byStructure[i] = i;
  std::sort(byStructure.begin(), byStructure.end(),
            [&](size_t a, size_t b) { return cands[a].structure > cands[b].structure; });
  // Real structure can't make the even and odd cycles anti-correlate, so the
  // most negative score is a measure of the noise.
  const Real top = cands[byStructure[0]].structure;
  const Real second = cands.size() > 1 ? cands[byStructure[1]].structure : 0;
  const Real noise = std::max(Real(0), -cands[byStructure.back()].structure);
  size_t strongest = 0;
  for (size_t i = 0; i < cands.size(); ++i) if (cands[i].ac > cands[strongest].ac) strongest = i;
  size_t bar = byStructure[0];
  if (!(top > 0 && top >= kPrimaryMargin * std::max({second, noise, Real(1e-12)}) &&
        cands[bar].ac >= kPrimaryMinAc * cands[strongest].ac))
    bar = strongest;
  const Candidate& c = cands[bar];

  Rhythm r;
  r.barPulses = c.pulses;
  r.barSec = median(c.periods);
  r.pulseSec = r.barSec / c.pulses;
  r.barScore = c.ac;
  std::vector<size_t> others;
  for (size_t i = 0; i < cands.size(); ++i) if (i != bar) others.push_back(i);
  std::sort(others.begin(), others.end(), [&](size_t a, size_t b) { return cands[a].ac > cands[b].ac; });
  for (size_t i = 0; i < others.size() && i < 2; ++i)
    r.alternatives.push_back({cands[others[i]].pulses, cands[others[i]].pulses * r.pulseSec, cands[others[i]].ac});
  for (size_t w = 0; w < windows.size(); ++w)
    r.tempoCurve.push_back({windows[w].startSec, 60 / c.periods[w]});
  measureBarDrift(e, r, maxLag);

  // Accents: energy and bass per pulse of the bar, windows aligned on energy,
  // rotated so the strongest pulse comes first, relative to it.
  std::vector<std::vector<Real>> energy, bass;
  for (size_t w = 0; w < windows.size(); ++w) {
    auto en = foldCycle(e.energy, windows[w].from, windows[w].to, rate, c.periods[w], c.pulses, -1);
    auto bs = foldCycle(e.bass, windows[w].from, windows[w].to, rate, c.periods[w], c.pulses, -1);
    Real me = 0, mb = 0;
    for (Real v : en) me += v;
    for (Real v : bs) mb += v;
    if (en.empty() || !(me > 0) || !(mb > 0)) continue;
    for (Real& v : en) v /= me / c.pulses;
    for (Real& v : bs) v /= mb / c.pulses;
    energy.push_back(std::move(en));
    bass.push_back(std::move(bs));
  }
  if (!energy.empty()) {
    const int n = c.pulses;
    const auto rot = alignRotations(energy);
    std::vector<Real> en(n, 0), bs(n, 0);
    for (size_t w = 0; w < energy.size(); ++w)
      for (int j = 0; j < n; ++j) {
        en[j] += energy[w][(j + rot[w]) % n];
        bs[j] += bass[w][(j + rot[w]) % n];
      }
    const int first = int(std::max_element(en.begin(), en.end()) - en.begin());
    const Real maxE = en[first], maxB = *std::max_element(bs.begin(), bs.end());
    for (int j = 0; j < n; ++j) {
      r.accentEnergy.push_back(std::round(en[(j + first) % n] / maxE * 100) / 100);
      r.accentBass.push_back(std::round(bs[(j + first) % n] / maxB * 100) / 100);
    }
    std::vector<std::vector<Real>> profiles;
    for (size_t w = 0; w < energy.size(); ++w) {
      std::vector<Real> pw(n);
      for (int j = 0; j < n; ++j) {
        const int k = (j + first + rot[w]) % n;
        pw[j] = energy[w][k] + bass[w][k];
      }
      profiles.push_back(std::move(pw));
    }
    measureGrouping(profiles, r);
  }
  return r;
}

// Beat jitter: per window of kJitterBeats beat intervals (kJitterHop apart),
// the mean absolute deviation of the intervals from their median, in % of the
// median; the median over the windows, so slow drift and the beat tracker's
// switches between note values do not count. The ticks are quantised to the
// tracker's frames (11.6 ms), which sets a floor of about 1 %.
constexpr size_t kJitterBeats = 8, kJitterHop = 4, kJitterMinIntervals = 20;

std::optional<Real> beatJitter(const std::vector<Real>& ticks) {
  std::vector<Real> ibi;
  for (size_t i = 1; i < ticks.size(); ++i)
    if (ticks[i] > ticks[i - 1]) ibi.push_back(ticks[i] - ticks[i - 1]);
  if (ibi.size() < kJitterMinIntervals) return std::nullopt;
  std::vector<Real> jitter;
  for (size_t s = 0; s + kJitterBeats <= ibi.size(); s += kJitterHop) {
    const std::vector<Real> w(ibi.begin() + s, ibi.begin() + s + kJitterBeats);
    const Real m = median(w);
    Real dev = 0;
    for (Real x : w) dev += std::abs(x - m);
    jitter.push_back(dev / Real(w.size()) / m * 100);
  }
  return std::round(median(jitter) * 100) / 100;
}

// Note onsets: log spectral flux (frames of kOnsetFrameSec, hop 1/4 frame,
// local mean removed), peaks at least kOnsetMinGapSec apart and above
// kOnsetRel times the 99th percentile, the time interpolated between frames.
constexpr Real kOnsetFrameSec = 0.023, kOnsetMinGapSec = 0.05, kOnsetRel = 0.1;

Onsets measureOnsets(const std::vector<Real>& audio, Real sr) {
  const int frameSize = 1 << int(std::lround(std::log2(kOnsetFrameSec * sr)));
  const int hop = frameSize / 4;
  const Real rate = sr / hop;
  auto window = make("Windowing", "type", "hann", "normalized", false, "zeroPhase", false);
  auto spectrum = make("Spectrum", "size", frameSize);
  std::vector<Real> frame(frameSize), windowed, spec, logPrev, logCur, flux;
  window->input("frame").set(frame);
  window->output("frame").set(windowed);
  spectrum->input("frame").set(windowed);
  spectrum->output("spectrum").set(spec);
  for (size_t s = 0; s + frameSize <= audio.size(); s += hop) {
    std::copy(audio.begin() + s, audio.begin() + s + frameSize, frame.begin());
    window->compute();
    spectrum->compute();
    logCur.resize(spec.size());
    for (size_t k = 0; k < spec.size(); ++k) logCur[k] = std::log1p(100 * spec[k]);
    Real v = 0;
    if (!logPrev.empty())
      for (size_t k = 0; k < logCur.size(); ++k) v += std::max(Real(0), logCur[k] - logPrev[k]);
    flux.push_back(v);
    std::swap(logPrev, logCur);
  }
  Onsets o;
  const long n = long(flux.size()), half = long(0.1 * rate);
  if (n < 3) return o;
  std::vector<Real> d(n);
  for (long i = 0; i < n; ++i) {
    Real sum = 0;
    const long a = std::max(0L, i - half), b = std::min(n - 1, i + half);
    for (long j = a; j <= b; ++j) sum += flux[j];
    d[i] = std::max(Real(0), flux[i] - sum / Real(b - a + 1));
  }
  std::vector<Real> sorted = d;
  const size_t k99 = size_t(0.99 * Real(n - 1));
  std::nth_element(sorted.begin(), sorted.begin() + k99, sorted.end());
  const Real threshold = kOnsetRel * sorted[k99];
  if (!(threshold > 0)) return o;
  const long gap = std::max(1L, long(kOnsetMinGapSec * rate));
  for (long i = 1; i + 1 < n; ++i) {
    if (d[i] < threshold) continue;
    bool peak = true;
    for (long j = std::max(0L, i - gap); j <= std::min(n - 1, i + gap) && peak; ++j)
      if (d[j] > d[i] || (d[j] == d[i] && j < i)) peak = false;
    if (!peak) continue;
    Real offset = 0;
    const Real denom = d[i - 1] - 2 * d[i] + d[i + 1];
    if (denom < 0) offset = std::clamp((d[i - 1] - d[i + 1]) / (2 * denom), Real(-0.5), Real(0.5));
    // flux[i] compares frame i with frame i-1: the onset lies between their
    // centres, half a hop before frame i's centre.
    o.times.push_back(((Real(i) + offset - 0.5) * hop + frameSize / 2) / sr);
    o.strengths.push_back(d[i]);
  }
  return o;
}

// Microtiming: note onsets placed on the bar grid.
//  - Bars: groups of B beat ticks, B the whole number of beats closest to the
//    rhythm's bar (1 when it is not close to one: then beats are the cycle).
//    The group start is the tick phase with the strongest onsets. Bars with a
//    beat interval more than kMicroMaxIntervalDev from the typical one (the
//    beat tracker switching note values) are left out.
//  - Each onset gets its position v in the bar, 0..1, linear between the
//    bar's first and last tick, and the nearest slot of a grid of B x s
//    points, s = 2, 3 or 4 per beat, whichever the onsets fit best.
//  - Per slot (used in at least kMicroMinSlotShare of the bars): the mean
//    offset from the even grid and the spread from bar to bar (median
//    absolute deviation), both in beats.
//  - withinBarPct: the slots' mean offsets relative to the first slot's (or
//    to their median when the first slot is not used), which removes the
//    tracker's latency, as the onset-weighted mean absolute value, in % of a
//    beat: how unevenly the bar is played. acrossBarsPct: the onset-weighted
//    mean of the spreads, in % of a beat: how much the timing varies from
//    bar to bar. profile: the slots' mean positions in the bar.
//  - npvi: normalized pairwise variability index of successive inter-onset
//    intervals up to two beats long.
constexpr Real kMicroMaxIntervalDev = 0.2, kMicroMinSlotShare = 0.25, kMicroFinerGain = 0.2;
constexpr int kMicroMinBars = 8;

// Beats per bar: the whole number of beat ticks closest to the rhythm's bar,
// 1 when the bar is not within 15 % of a whole number of beats (or over 12).
int beatsPerBar(const std::vector<Real>& ticks, const Rhythm& r) {
  std::vector<Real> ibi;
  for (size_t i = 1; i < ticks.size(); ++i) ibi.push_back(ticks[i] - ticks[i - 1]);
  const Real beat = median(ibi);
  if (!(beat > 0)) return 1;
  const Real ratio = r.barSec / beat;
  const int B = int(std::lround(ratio));
  return (B < 1 || B > 12 || std::abs(ratio - B) > 0.15 * B) ? 1 : B;
}

std::optional<Rhythm::Microtiming> measureMicrotiming(const std::vector<Real>& ticks, const Rhythm& r,
                                                     const Onsets& on) {
  if (ticks.size() < 2 * kMicroMinBars) return std::nullopt;
  std::vector<Real> ibi;
  for (size_t i = 1; i < ticks.size(); ++i) ibi.push_back(ticks[i] - ticks[i - 1]);
  const Real beat = median(ibi);
  if (!(beat > 0)) return std::nullopt;
  const int B = beatsPerBar(ticks, r);
  if (on.times.size() < size_t(4 * kMicroMinBars)) return std::nullopt;

  // Phase: the tick offset whose ticks carry the strongest onsets.
  const auto strengthNear = [&](Real t) {
    const auto it = std::lower_bound(on.times.begin(), on.times.end(), t - 0.05);
    Real best = 0;
    for (auto j = it; j != on.times.end() && *j <= t + 0.05; ++j)
      best = std::max(best, on.strengths[size_t(j - on.times.begin())]);
    return best;
  };
  int phase = 0;
  if (B > 1) {
    std::vector<Real> sum(B, 0);
    for (size_t i = 0; i < ticks.size(); ++i) sum[i % B] += strengthNear(ticks[i]);
    phase = int(std::max_element(sum.begin(), sum.end()) - sum.begin());
  }

  // Positions in the bar of the onsets in usable bars.
  std::vector<Real> pos;
  std::vector<int> barOf;
  int bars = 0;
  for (size_t b = size_t(phase); b + B < ticks.size(); b += size_t(B)) {
    bool ok = true;
    for (int k = 0; k < B && ok; ++k)
      ok = std::abs(ibi[b + k] / beat - 1) <= kMicroMaxIntervalDev;
    if (!ok) continue;
    const Real t0 = ticks[b], t1 = ticks[b + B];
    const auto first = std::lower_bound(on.times.begin(), on.times.end(), t0 - 0.5 * (t1 - t0) / (2 * B));
    for (auto j = first; j != on.times.end(); ++j) {
      Real v = (*j - t0) / (t1 - t0);
      if (v >= 1 - 0.5 / (2 * B)) break;  // the next bar's first slot
      pos.push_back(v);
      barOf.push_back(bars);
    }
    ++bars;
  }
  if (bars < kMicroMinBars || pos.size() < size_t(2 * bars)) return std::nullopt;

  // Grid: s per beat with the smallest mean distance to the nearest slot,
  // in slots (0.25 for random onsets); a finer grid only when at least
  // kMicroFinerGain better.
  int s = 2;
  Real bestDev = 1;
  for (int c : {2, 3, 4}) {
    Real m = 0;
    for (Real v : pos) m += std::abs(v * B * c - std::round(v * B * c));
    m /= Real(pos.size());
    if (m < bestDev * (1 - kMicroFinerGain)) { bestDev = m; s = c; }
  }
  const int N = B * s;

  // Per slot: offsets (in beats) of the onsets assigned to it, one per bar
  // (the strongest is not known here; the first is taken).
  std::vector<std::vector<Real>> offsets(N);
  std::vector<int> lastBar(N, -1);
  for (size_t i = 0; i < pos.size(); ++i) {
    const long k = std::lround(pos[i] * N);
    const int slot = int(((k % N) + N) % N);
    if (lastBar[slot] == barOf[i]) continue;
    lastBar[slot] = barOf[i];
    Real d = pos[i] * N - Real(k);  // in slots
    offsets[slot].push_back(d / s);  // in beats
  }
  struct Slot { int index; Real mean, spread; size_t count; };
  std::vector<Slot> used;
  for (int k = 0; k < N; ++k) {
    if (offsets[k].size() < size_t(std::ceil(kMicroMinSlotShare * bars))) continue;
    const Real m = median(offsets[k]);
    std::vector<Real> dev;
    for (Real d : offsets[k]) dev.push_back(std::abs(d - m));
    used.push_back({k, m, median(dev), offsets[k].size()});
  }
  if (used.size() < 2) return std::nullopt;
  // Reference: the bar's first slot when it is used (onsets on the downbeat
  // tick measure the tracker's latency), else the median slot offset.
  Real common;
  if (used.front().index == 0) {
    common = used.front().mean;
  } else {
    std::vector<Real> means;
    for (const auto& u : used) for (size_t c = 0; c < u.count; ++c) means.push_back(u.mean);
    common = median(means);
  }
  Real within = 0, across = 0, total = 0;
  for (const auto& u : used) {
    within += std::abs(u.mean - common) * Real(u.count);
    across += u.spread * Real(u.count);
    total += Real(u.count);
  }

  Rhythm::Microtiming m;
  m.beatsPerBar = B;
  m.perBeat = s;
  m.bars = bars;
  m.withinBarPct = std::round(within / total * 100 * 10) / 10;
  m.acrossBarsPct = std::round(across / total * 100 * 10) / 10;
  for (const auto& u : used) {
    Real v = (Real(u.index) / s + u.mean - common) / B;
    v -= std::floor(v + 0.0005);  // keep the bar's first slot at 0, not 0.999
    m.profile.push_back(std::round(v * 1000) / 1000);
  }
  std::sort(m.profile.begin(), m.profile.end());

  // nPVI over successive inter-onset intervals up to two beats.
  Real sum = 0;
  size_t pairs = 0;
  for (size_t i = 2; i < on.times.size(); ++i) {
    const Real a = on.times[i - 1] - on.times[i - 2], b = on.times[i] - on.times[i - 1];
    if (a > 2 * beat || b > 2 * beat) continue;
    sum += std::abs(a - b) / ((a + b) / 2);
    ++pairs;
  }
  if (pairs == 0) return std::nullopt;
  m.npvi = std::round(100 * sum / Real(pairs) * 10) / 10;
  return m;
}

// Tune structure (#64). Most dance music is a tune of about 8 bars played
// several times, sometimes two or more tunes in turn (AAAABBBB). On the beat
// ticks: the tune period is the lag at which the beat chroma repeats best
// (between kTuneMinSec and kTuneMaxSec; a lag whose double repeats as well is
// preferred, and of near-equal lags the shortest). The passes start at the
// phase where every pass has a similar pass elsewhere (a pass that straddles
// two tunes has none). Leading and trailing passes without such a twin are
// intro and outro. Passes are labelled by average-linkage clustering of their
// chroma. A jump goes from a pass boundary back to an earlier one where the
// following pass has the same label, scored by the chroma just before and
// after both boundaries and the loudness there; the end of the last pass can
// jump back too. The tick grid is used because a pass of whole bars is a
// whole number of ticks even when a tick is not a whole number of pulses.
constexpr Real kTuneMinSec = 6, kTuneMaxSec = 45, kTuneNearEqual = 0.04;
constexpr Real kTwinMin = 0.6;          // pass similarity that counts as a repeat
constexpr Real kTwinMedianMin = 0.5;    // below this the track has no clear tune
constexpr Real kLabelLink = 0.5;        // mean similarity to merge two labels
constexpr Real kJumpMin = 0.75;         // weaker jumps are not reported
constexpr int kJumpContext = 4;         // ticks compared on each side of a boundary
constexpr int kMinRepeatedPasses = 3;
constexpr size_t kMaxJumpsPerBoundary = 3, kMaxJumps = 64;
constexpr int kChromaBins = 12;

// Chroma frames (HPCP, kChromaBins per frame) and frame energy, at a fixed hop.
struct ChromaFrames {
  Real hopSec = 0, centreSec = 0;  // time of frame i: centreSec + i * hopSec
  std::vector<std::array<Real, kChromaBins>> hpcp;
  std::vector<Real> energy;
};

std::optional<Structure> measureStructure(const ChromaFrames& c, const std::vector<Real>& beatTicks,
                                          const std::optional<Rhythm>& rhythm) {
  if (beatTicks.size() < 32 || c.hpcp.empty() || !(c.hopSec > 0)) return std::nullopt;
  // The tracker often misses the first beat and stops before the end, which
  // would cut the first and last pass short: extend the ticks at the median
  // interval to cover the whole track.
  std::vector<Real> ticks;
  {
    std::vector<Real> d;
    for (size_t i = 1; i < beatTicks.size(); ++i) d.push_back(beatTicks[i] - beatTicks[i - 1]);
    const Real step = median(d);
    if (!(step > 0)) return std::nullopt;
    const Real endSec = c.centreSec + c.hpcp.size() * c.hopSec;
    for (Real t = beatTicks.front() - step; t > -step / 2; t -= step) ticks.insert(ticks.begin(), std::max(t, Real(0)));
    ticks.insert(ticks.end(), beatTicks.begin(), beatTicks.end());
    for (Real t = beatTicks.back() + step; t <= endSec; t += step) ticks.push_back(t);
  }
  // Mean chroma and energy per tick interval.
  const int n = int(ticks.size()) - 1;
  std::vector<std::array<Real, kChromaBins>> B(n);
  std::vector<Real> E(n, 0);
  for (int i = 0; i < n; ++i) {
    long a = std::lround((ticks[i] - c.centreSec) / c.hopSec);
    long b = std::lround((ticks[i + 1] - c.centreSec) / c.hopSec);
    a = std::clamp(a, 0L, long(c.hpcp.size()) - 1);
    b = std::clamp(std::max(b, a + 1), 1L, long(c.hpcp.size()));
    B[i].fill(0);
    for (long j = a; j < b; ++j) {
      for (int k = 0; k < kChromaBins; ++k) B[i][k] += c.hpcp[j][k];
      E[i] += c.energy[j];
    }
    E[i] /= Real(b - a);
  }
  // Remove the track's mean chroma (drone, key), unit length per tick.
  std::array<Real, kChromaBins> mean{};
  for (const auto& v : B) for (int k = 0; k < kChromaBins; ++k) mean[k] += v[k] / n;
  for (auto& v : B) {
    Real norm = 0;
    for (int k = 0; k < kChromaBins; ++k) { v[k] -= mean[k]; norm += v[k] * v[k]; }
    norm = std::sqrt(norm) + Real(1e-9);
    for (Real& x : v) x /= norm;
  }
  const auto dot = [&](int i, int j) {
    Real s = 0;
    for (int k = 0; k < kChromaBins; ++k) s += B[i][k] * B[j][k];
    return s;
  };
  // Similarity of a run of `len` ticks at i with the run at j (cosine over the run).
  const auto runSim = [&](int i, int j, int len) {
    Real s = 0;
    for (int m = 0; m < len; ++m) s += dot(i + m, j + m);
    return s / len;  // each tick has unit length, so this is the run cosine
  };

  // Tune period.
  std::vector<Real> ibi;
  for (size_t i = 1; i < ticks.size(); ++i) ibi.push_back(ticks[i] - ticks[i - 1]);
  const Real tick = median(ibi);
  if (!(tick > 0)) return std::nullopt;
  const int maxLag = std::min(n / 3, int(kTuneMaxSec / tick) + 1);
  std::vector<Real> L(maxLag + 2, -1);
  for (int l = 1; l <= maxLag + 1 && l < n; ++l) {
    Real s = 0;
    for (int i = 0; i + l < n; ++i) s += dot(i, i + l);
    L[l] = s / (n - l);
  }
  std::vector<int> cand;
  for (int l = 2; l <= maxLag; ++l)
    if (l * tick >= kTuneMinSec && L[l] >= L[l - 1] && L[l] >= L[l + 1]) cand.push_back(l);
  if (cand.empty()) return std::nullopt;
  const auto tuneScore = [&](int l) {
    if (2 * l + 1 < int(L.size())) return Real(0.5) * L[l] + Real(0.5) * std::max({L[2 * l - 1], L[2 * l], L[2 * l + 1]});
    return L[l];
  };
  Real bestScore = -9;
  for (int l : cand) bestScore = std::max(bestScore, tuneScore(l));
  int P = 0;
  for (int l : cand) if (tuneScore(l) >= bestScore - kTuneNearEqual) { P = l; break; }
  if (n / P < kMinRepeatedPasses) return std::nullopt;

  // Phase: every pass should have a twin elsewhere.
  struct Layout { std::vector<int> starts; std::vector<std::vector<Real>> M; std::vector<Real> twin; Real score = -9; };
  const auto layout = [&](int phase) {
    Layout y;
    for (int s = phase; s + P <= n; s += P) y.starts.push_back(s);
    const size_t K = y.starts.size();
    y.M.assign(K, std::vector<Real>(K, 1));
    y.twin.assign(K, -1);
    for (size_t a = 0; a < K; ++a)
      for (size_t b = a + 1; b < K; ++b) y.M[a][b] = y.M[b][a] = runSim(y.starts[a], y.starts[b], P);
    for (size_t a = 0; a < K; ++a)
      for (size_t b = 0; b < K; ++b) if (a != b) y.twin[a] = std::max(y.twin[a], y.M[a][b]);
    if (K > 1) y.score = std::accumulate(y.twin.begin(), y.twin.end(), Real(0)) / K;
    return y;
  };
  Layout best;
  for (int phase = 0; phase < P; ++phase) {
    Layout y = layout(phase);
    if (y.score > best.score) best = std::move(y);
  }
  const auto& starts = best.starts;
  const auto& twin = best.twin;
  size_t k0 = 0, k1 = starts.size();
  while (k0 < k1 && twin[k0] < kTwinMin) ++k0;
  while (k1 > k0 && twin[k1 - 1] < kTwinMin) --k1;
  if (int(k1 - k0) < kMinRepeatedPasses) return std::nullopt;
  if (median(std::vector<Real>(twin.begin() + k0, twin.begin() + k1)) < kTwinMedianMin) return std::nullopt;

  // Labels: average-linkage clustering of the passes k0..k1-1.
  std::vector<std::vector<size_t>> clusters;
  for (size_t k = k0; k < k1; ++k) clusters.push_back({k});
  while (clusters.size() > 1) {
    Real top = -9;
    size_t ba = 0, bb = 0;
    for (size_t a = 0; a < clusters.size(); ++a)
      for (size_t b = a + 1; b < clusters.size(); ++b) {
        Real s = 0;
        for (size_t i : clusters[a]) for (size_t j : clusters[b]) s += best.M[i][j];
        s /= Real(clusters[a].size() * clusters[b].size());
        if (s > top) { top = s; ba = a; bb = b; }
      }
    if (top < kLabelLink) break;
    clusters[ba].insert(clusters[ba].end(), clusters[bb].begin(), clusters[bb].end());
    clusters.erase(clusters.begin() + long(bb));
  }
  std::sort(clusters.begin(), clusters.end(),
            [](const auto& a, const auto& b) { return *std::min_element(a.begin(), a.end()) < *std::min_element(b.begin(), b.end()); });
  std::vector<char> label(starts.size(), '?');
  for (size_t c2 = 0; c2 < clusters.size(); ++c2)
    for (size_t k : clusters[c2]) label[k] = c2 < 26 ? char('A' + c2) : char('a' + std::min<size_t>(c2 - 26, 25));

  const auto T = [&](int i) { return ticks[std::clamp(i, 0, n)]; };
  Structure s;
  s.tuneTicks = P;
  s.tuneSec = P * tick;
  if (rhythm && rhythm->barSec > 0) s.tuneBars = s.tuneSec / rhythm->barSec;
  if (rhythm && rhythm->pulseSec > 0) s.tunePulses = int(std::lround(s.tuneSec / rhythm->pulseSec));
  s.introEnd = T(starts[k0]);
  s.outroStart = T(starts[k1 - 1] + P);
  for (size_t k = k0; k < k1; ++k)
    s.passes.push_back({label[k], T(starts[k]), T(starts[k] + P), std::clamp(twin[k], Real(0), Real(1))});

  // Jumps. Boundary of pass k = its start; the pass after it is pass k.
  const int ctx = kJumpContext;
  const auto level = [&](int b) {
    Real sum = 0;
    int cnt = 0;
    for (int i = std::max(0, b - ctx); i < std::min(n, b + ctx); ++i) { sum += E[i]; ++cnt; }
    return cnt ? sum / cnt : Real(0);
  };
  const auto levelMatch = [&](int a, int b) {
    const Real la = level(a), lb = level(b);
    if (!(la > 0) || !(lb > 0)) return Real(0);
    return std::max(Real(0), 1 - std::abs(std::log(la / lb)) / std::log(Real(2)));
  };
  const auto addBest = [&](std::vector<Structure::Jump>& from) {
    std::sort(from.begin(), from.end(), [](const auto& a, const auto& b) { return a.score > b.score; });
    if (from.size() > kMaxJumpsPerBoundary) from.resize(kMaxJumpsPerBoundary);
    s.jumps.insert(s.jumps.end(), from.begin(), from.end());
  };
  for (size_t i = k0 + 1; i < k1; ++i) {
    std::vector<Structure::Jump> from;
    for (size_t j = k0; j < i; ++j) {
      if (label[i] != label[j]) continue;
      const int bi = starts[i], bj = starts[j];
      if (bi < ctx || bj < ctx || bi + ctx > n || bj + ctx > n) continue;
      const Real score = Real(0.4) * runSim(bi - ctx, bj - ctx, ctx) + Real(0.4) * runSim(bi, bj, ctx) +
                         Real(0.2) * levelMatch(bi, bj);
      if (score >= kJumpMin) from.push_back({T(bi), T(bj), score});
    }
    addBest(from);
  }
  {  // from the end of the last pass back to the start of a pass; what would
     // follow the end is not known, so only the chroma before both counts
    std::vector<Structure::Jump> from;
    const int be = starts[k1 - 1] + P;
    for (size_t j = k0; j < k1; ++j) {
      const int bj = starts[j];
      if (be < ctx || bj < ctx || be > n) continue;
      const Real score = Real(0.6) * runSim(be - ctx, bj - ctx, ctx) + Real(0.2) + Real(0.2) * levelMatch(be - ctx, bj - ctx);
      if (score >= kJumpMin) from.push_back({T(be), T(bj), score});
    }
    addBest(from);
  }
  std::sort(s.jumps.begin(), s.jumps.end(), [](const auto& a, const auto& b) { return a.score > b.score; });
  if (s.jumps.size() > kMaxJumps) s.jumps.resize(kMaxJumps);
  std::sort(s.jumps.begin(), s.jumps.end(),
            [](const auto& a, const auto& b) { return a.from != b.from ? a.from < b.from : a.score > b.score; });
  return s;
}

Features analyze(const std::string& file, const Options& opt) {
  Features f;
  const Real sr = opt.sampleRate;

  // Decode once, at the file's own sample rate.
  std::vector<StereoSample> stereo;
  Real nativeRate = 0;
  int channels = 0;
  {
    int bitRate = 0;
    std::string md5, codec;
    // Standard-mode algorithms require every output to be bound.
    auto loader = make("AudioLoader", "filename", file);
    loader->output("audio").set(stereo);
    loader->output("sampleRate").set(nativeRate);
    loader->output("numberChannels").set(channels);
    loader->output("md5").set(md5);
    loader->output("bit_rate").set(bitRate);
    loader->output("codec").set(codec);
    loader->compute();
  }
  if (stereo.empty() || nativeRate <= 0) throw EssentiaException("no audio decoded from ", file);
  if (channels == 1) {  // mono: play it as dual mono
    for (auto& s : stereo) s.second = s.first;
  }

  measureLoudness(stereo, nativeRate, f);

  // Mono analysis signal at the analysis rate, as MonoLoader makes it.
  // RhythmExtractor2013 assumes 44.1 kHz input, so it gets its own copy at
  // that rate when the analysis rate differs.
  std::vector<Real> audio, rhythmAudio;
  {
    std::vector<Real> mono;
    auto mixer = make("MonoMixer");
    mixer->input("audio").set(stereo);
    mixer->input("numberChannels").set(channels);
    mixer->output("audio").set(mono);
    mixer->compute();
    stereo.clear();
    stereo.shrink_to_fit();
    if (sr != kRhythmRate) rhythmAudio = resample(mono, nativeRate, kRhythmRate);
    audio = resample(std::move(mono), nativeRate, sr);
  }
  if (audio.empty()) throw EssentiaException("no audio decoded from ", file);
  f.duration = audio.size() / sr;

  // Digital silence has no tempo, key or tuning: leave them unknown.
  const bool silent = isDigitalSilence(audio);

  // Tempo + beats, at 44.1 kHz.
  if (!silent) {
    auto rhythm = make("RhythmExtractor2013", "method", opt.rhythmMethod);
    Real bpm = 0, confidence = 0;
    std::vector<Real> estimates, intervals;
    rhythm->input("signal").set(sr == kRhythmRate ? audio : rhythmAudio);
    rhythm->output("bpm").set(bpm);
    rhythm->output("ticks").set(f.ticks);
    rhythm->output("confidence").set(confidence);
    rhythm->output("estimates").set(estimates);
    rhythm->output("bpmIntervals").set(intervals);
    rhythm->compute();
    if (bpm > 0) {  // 0: no tempo found
      f.bpm = bpm;
      f.bpmConfidence = confidence;
    }
  }
  rhythmAudio.clear();
  rhythmAudio.shrink_to_fit();

  // Tuning frequency (interesting for non-440 Hz folk instruments), over the
  // whole file and per kTuningSegmentSec segment for its spread. The same
  // pass collects the chroma frames for the tune structure.
  ChromaFrames chroma;
  if (!silent) {
    const int frameSize = 4096, hopSize = 2048;
    // SpectralPeaks reports the first bin of its range as a peak, at the
    // bin's own frequency, whenever the spectrum still rises there (bass).
    // That bin is a fixed number of cents off (434.19 Hz at 44.1 kHz) and
    // would win the histogram, so peaks within two bins of either end of the
    // range are dropped.
    const Real kPeakMinHz = 40, kPeakMaxHz = 5000, edge = 2 * sr / frameSize;
    auto cutter = make("FrameCutter", "frameSize", frameSize, "hopSize", hopSize,
                       "startFromZero", true);
    auto window = make("Windowing", "type", "blackmanharris62");
    auto spectrum = make("Spectrum", "size", frameSize);
    auto peaks = make("SpectralPeaks", "sampleRate", sr, "maxPeaks", 60,
                      "minFrequency", kPeakMinHz, "maxFrequency", kPeakMaxHz,
                      "orderBy", "magnitude", "magnitudeThreshold", 1e-5);
    auto tuning = make("TuningFrequency");
    auto segmentTuning = make("TuningFrequency");
    // Chroma for the tune structure, from the same peaks. The reference stays
    // at 440 Hz: a tuning offset shifts every frame alike, which does not
    // change how similar two frames are.
    auto hpcp = make("HPCP", "size", kChromaBins, "sampleRate", sr, "minFrequency", kPeakMinHz,
                     "maxFrequency", kPeakMaxHz);

    std::vector<Real> frame, windowed, spec, allFreqs, allMags, freqs, mags, pcp;
    hpcp->input("frequencies").set(freqs);
    hpcp->input("magnitudes").set(mags);
    hpcp->output("hpcp").set(pcp);
    chroma.hopSec = hopSize / sr;
    chroma.centreSec = frameSize / (2 * sr);
    cutter->input("signal").set(audio);
    cutter->output("frame").set(frame);
    window->input("frame").set(frame);
    window->output("frame").set(windowed);
    spectrum->input("frame").set(windowed);
    spectrum->output("spectrum").set(spec);
    peaks->input("spectrum").set(spec);
    peaks->output("frequencies").set(allFreqs);
    peaks->output("magnitudes").set(allMags);
    Real frequency = 0, cents = 0, segmentFrequency = 0, segmentCents = 0;
    for (auto* t : {tuning.get(), segmentTuning.get()}) {
      t->input("frequencies").set(freqs);
      t->input("magnitudes").set(mags);
    }
    tuning->output("tuningFrequency").set(frequency);
    tuning->output("tuningCents").set(cents);
    segmentTuning->output("tuningFrequency").set(segmentFrequency);
    segmentTuning->output("tuningCents").set(segmentCents);

    const size_t framesPerSegment = size_t(kTuningSegmentSec * sr / hopSize);
    const size_t minSegmentFrames = framesPerSegment / 3;  // enough sound to count
    std::vector<Real> segments;  // tuning of each segment, Hz
    size_t index = 0, measured = 0, segmentMeasured = 0;
    const auto endSegment = [&] {
      if (segmentMeasured >= minSegmentFrames) segments.push_back(segmentFrequency);
      segmentTuning->reset();
      segmentMeasured = 0;
    };
    for (;; ++index) {
      cutter->compute();
      if (frame.empty()) break;
      if (index > 0 && index % framesPerSegment == 0) endSegment();
      chroma.hpcp.emplace_back().fill(0);
      chroma.energy.push_back(0);
      if (isSilent(frame)) continue;
      window->compute();
      spectrum->compute();
      peaks->compute();
      freqs.clear();
      mags.clear();
      for (size_t i = 0; i < allFreqs.size(); ++i) {
        if (allFreqs[i] < kPeakMinHz + edge || allFreqs[i] > kPeakMaxHz - edge) continue;
        freqs.push_back(allFreqs[i]);
        mags.push_back(allMags[i]);
      }
      Real energy = 0;
      for (Real v : spec) energy += v * v;
      chroma.energy.back() = energy;
      if (!freqs.empty()) {
        hpcp->compute();
        for (int k = 0; k < kChromaBins && k < int(pcp.size()); ++k) chroma.hpcp.back()[k] = pcp[k];
      }
      tuning->compute();  // accumulates; output is the running estimate
      segmentTuning->compute();
      ++measured;
      ++segmentMeasured;
    }
    endSegment();
    if (measured > 0) {
      f.tuningFrequency = frequency;
      f.tuningCents = cents;
      f.tuningSpreadCents = tuningSpread(segments, frequency);
    }
  }

  // Key / mode, on the measured tuning. A weak key is reported as unknown.
  if (!silent) {
    auto key = make("KeyExtractor", "sampleRate", sr,
                    "tuningFrequency", f.tuningFrequency.value_or(Real(440)));
    key->input("audio").set(audio);
    key->output("key").set(f.key);
    key->output("scale").set(f.scale);
    key->output("strength").set(f.keyStrength.emplace());
    key->compute();
    if (*f.keyStrength < kMinKeyStrength) {
      f.key.clear();
      f.scale.clear();
    }
  }

  // Loudness.
  {
    auto rg = make("ReplayGain", "sampleRate", sr);
    rg->input("signal").set(audio);
    rg->output("replayGain").set(f.replayGain);
    rg->compute();

    auto dc = make("DynamicComplexity", "sampleRate", sr);
    dc->input("signal").set(audio);
    dc->output("dynamicComplexity").set(f.dynamicComplexity);
    dc->output("loudness").set(f.loudness);
    dc->compute();
  }

  // How many frequencies are used.
  if (!silent) measureSpectrum(audio, sr, f);

  // Pulse, bar, accents and tempo curve.
  if (!silent) f.rhythm = measureRhythm(audio, sr);
  // Note onsets, for microtiming, downbeats and --onsets.
  std::optional<Onsets> onsets;
  if (!silent && (f.rhythm || opt.onsets || opt.downbeats)) onsets = measureOnsets(audio, sr);
  if (f.rhythm) {
    f.rhythm->tempoStability.jitterPct = beatJitter(f.ticks);
    f.rhythm->microtiming = measureMicrotiming(f.ticks, *f.rhythm, *onsets);
  }

  // Passes of the tune and loop jump points.
  if (!silent) f.structure = measureStructure(chroma, f.ticks, f.rhythm);
  chroma = ChromaFrames();

  // Silence at start and end.
  f.silenceThresholdDb = opt.silenceAuto ? autoSilenceThreshold(f, opt.silenceThresholdDb)
                                         : opt.silenceThresholdDb;
  measureSilence(audio, sr, f.silenceThresholdDb, f);

  // Waveform.
  if (opt.waveformBins > 0) f.waveform = measureWaveform(audio, opt.waveformBins);

  // Downbeats (needs the beat ticks).
  if (opt.downbeats) {
    // --meter, else the beats in the measured bar; for an even number also
    // twice it (see measureDownbeats), never for an odd one (3 must not
    // become 6). When the beat ticks do not divide the bar (a 3/8 bar with a
    // tick every two eighths), there are no downbeats on the ticks and the
    // meter is the bar in pulses; without a bar, none (#49).
    const Onsets* on = onsets ? &*onsets : nullptr;
    int used = 0;
    if (opt.meter > 0) {
      f.downbeatIndexes = measureDownbeats(audio, f.ticks, sr, {opt.meter}, on, used);
      f.downbeatMeter = opt.meter;
    } else if (f.rhythm) {
      const int B = beatsPerBar(f.ticks, *f.rhythm);
      if (B >= 2) {
        std::vector<int> meters{B};
        if (B % 2 == 0 && 2 * B <= 12) meters.push_back(2 * B);
        f.downbeatIndexes = measureDownbeats(audio, f.ticks, sr, meters, on, used);
        f.downbeatMeter = used;
      } else if (f.rhythm->barPulses >= 2 && f.rhythm->barPulses <= 12) {
        f.downbeatMeter = f.rhythm->barPulses;
      }
    }
  }
  if (opt.onsets) f.onsets = std::move(onsets);

  // Fingerprint; none for digital silence.
  if (opt.fingerprint && !isDigitalSilence(audio)) measureFingerprint(audio, sr, f);

  return f;
}

void printNumbers(std::ostream& o, const std::vector<Real>& v) {
  o << "[";
  for (size_t i = 0; i < v.size(); ++i) o << (i ? ", " : "") << jsonNum(v[i]);
  o << "]";
}

// The "rhythm" member's value; `in` is the indent of the member.
void printRhythm(std::ostream& o, const std::optional<Rhythm>& r, const std::string& in) {
  if (!r) { o << "null"; return; }
  const std::string in2 = in + "  ", in3 = in2 + "  ";
  o << "{\n"
    << in2 << "\"schema\": " << kSchema << ",\n"
    << in2 << "\"pulseSec\": " << jsonSeconds(r->pulseSec) << ",\n"
    << in2 << "\"barPulses\": " << r->barPulses << ",\n"
    << in2 << "\"barSec\": " << jsonSeconds(r->barSec) << ",\n"
    << in2 << "\"barsPerMin\": " << jsonNum(Real(std::round(600 / r->barSec) / 10)) << ",\n"
    << in2 << "\"barScore\": " << jsonNum(Real(std::round(r->barScore * 100) / 100)) << ",\n"
    << in2 << "\"alternatives\": [";
  for (size_t i = 0; i < r->alternatives.size(); ++i) {
    const auto& a = r->alternatives[i];
    o << (i ? ", " : "") << "{\"pulses\": " << a.pulses << ", \"sec\": " << jsonSeconds(a.sec)
      << ", \"score\": " << jsonNum(Real(std::round(a.score * 100) / 100)) << "}";
  }
  o << "],\n"
    << in2 << "\"accents\": {\n" << in3 << "\"energy\": ";
  printNumbers(o, r->accentEnergy);
  o << ",\n" << in3 << "\"bass\": ";
  printNumbers(o, r->accentBass);
  o << "\n" << in2 << "},\n"
    << in2 << "\"grouping\": ";
  if (r->grouping.empty()) {
    o << "null";
  } else {
    o << "{\"parts\": [";
    for (size_t i = 0; i < r->grouping.size(); ++i) o << (i ? ", " : "") << r->grouping[i];
    o << "], \"score\": " << jsonNum(Real(std::round(r->groupingScore * 100) / 100)) << "}";
  }
  o << ",\n"
    << in2 << "\"tempoCurve\": [";
  for (size_t i = 0; i < r->tempoCurve.size(); ++i)
    o << (i ? ", " : "") << "{\"startSec\": " << jsonSeconds(r->tempoCurve[i].startSec)
      << ", \"barsPerMin\": " << jsonNum(Real(std::round(r->tempoCurve[i].barsPerMin * 10) / 10)) << "}";
  o << "],\n" << in2 << "\"tempoStability\": ";
  const auto& t = r->tempoStability;
  o << "{\"jitterPct\": " << jsonNum(t.jitterPct) << ", \"driftPct\": " << jsonNum(t.driftPct)
    << ", \"slopePctPerMin\": " << jsonNum(t.slopePctPerMin) << "},\n"
    << in2 << "\"microtiming\": ";
  if (const auto& m = r->microtiming) {
    o << "{\"npvi\": " << jsonNum(m->npvi) << ", \"withinBarPct\": " << jsonNum(m->withinBarPct)
      << ", \"acrossBarsPct\": " << jsonNum(m->acrossBarsPct) << ", \"beatsPerBar\": " << m->beatsPerBar
      << ", \"perBeat\": " << m->perBeat << ", \"bars\": " << m->bars << ", \"profile\": ";
    printNumbers(o, m->profile);
    o << "}";
  } else {
    o << "null";
  }
  o << "\n" << in << "}";
}

// The "structure" member's value; `in` is the indent of the member.
void printStructure(std::ostream& o, const std::optional<Structure>& s, Real duration, const std::string& in) {
  if (!s) { o << "null"; return; }
  const std::string in2 = in + "  ", in3 = in2 + "  ";
  o << "{\n"
    << in2 << "\"schema\": " << kSchema << ",\n"
    << in2 << "\"tuneSec\": " << jsonSeconds(s->tuneSec) << ",\n"
    << in2 << "\"tuneBeats\": " << s->tuneTicks << ",\n"
    << in2 << "\"tuneBars\": "
    << jsonNum(s->tuneBars ? std::optional<Real>(std::round(*s->tuneBars * 10) / 10) : std::nullopt) << ",\n"
    << in2 << "\"tunePulses\": " << jsonInt(s->tunePulses) << ",\n"
    << in2 << "\"intro\": [0, " << jsonSeconds(s->introEnd) << "],\n"
    << in2 << "\"outro\": [" << jsonSeconds(s->outroStart) << ", " << jsonSeconds(std::max(duration, s->outroStart)) << "],\n"
    << in2 << "\"form\": \"";
  for (const auto& p : s->passes) o << p.label;
  o << "\",\n" << in2 << "\"passes\": [";
  for (size_t i = 0; i < s->passes.size(); ++i) {
    const auto& p = s->passes[i];
    o << (i ? "," : "") << "\n" << in3 << "{\"label\": \"" << p.label << "\", \"start\": " << jsonSeconds(p.start)
      << ", \"end\": " << jsonSeconds(p.end)
      << ", \"confidence\": " << jsonNum(Real(std::round(p.confidence * 100) / 100)) << "}";
  }
  o << (s->passes.empty() ? "" : "\n" + in2) << "],\n" << in2 << "\"jumps\": [";
  for (size_t i = 0; i < s->jumps.size(); ++i) {
    const auto& j = s->jumps[i];
    o << (i ? "," : "") << "\n" << in3 << "{\"from\": " << jsonSeconds(j.from) << ", \"to\": " << jsonSeconds(j.to)
      << ", \"score\": " << jsonNum(Real(std::round(j.score * 100) / 100)) << "}";
  }
  o << (s->jumps.empty() ? "" : "\n" + in2) << "]\n" << in << "}";
}

// Indentation: `indent` is the outer indent; members use indent + 2 spaces.
void printFile(std::ostream& o, const std::string& file, const Features& f,
               const Options& opt, const std::string& indent) {
  const std::string in = indent + "  ";
  const std::string in2 = in + "  ";
  o << indent << "{\n"
    << in << "\"schema\": " << kSchema << ",\n"
    << jsonFileMembers(file, in)
    << in << "\"duration\": " << jsonSeconds(f.duration) << ",\n"
    << in << "\"bpm\": " << jsonNum(f.bpm) << ",\n"
    << in << "\"bpm_confidence\": " << jsonNum(f.bpmConfidence) << ",\n"
    << in << "\"key_pitch\": " << jsonInt(keyPitch(f.key)) << ",\n"
    << in << "\"key_mode\": " << jsonInt(keyMode(f.scale)) << ",\n"
    << in << "\"key_strength\": " << jsonNum(f.keyStrength) << ",\n"
    << in << "\"tuning_frequency\": " << jsonNum(f.tuningFrequency) << ",\n"
    << in << "\"tuning_cents\": " << jsonNum(f.tuningCents) << ",\n"
    << in << "\"tuning_spread_cents\": " << jsonNum(f.tuningSpreadCents) << ",\n"
    << in << "\"replay_gain_db\": " << jsonNum(f.replayGain) << ",\n"
    << in << "\"loudness_db\": " << jsonNum(f.loudness) << ",\n"
    << in << "\"dynamic_complexity\": " << jsonNum(f.dynamicComplexity) << ",\n"
    << in << "\"spectral_complexity\": " << jsonNum(f.spectralComplexity) << ",\n"
    << in << "\"spectral_entropy\": " << jsonNum(f.spectralEntropy) << ",\n"
    << in << "\"silence\": {\n"
    << in2 << "\"schema\": " << kSchema << ",\n"
    << in2 << "\"thresholdDb\": " << jsonNum(Real(std::round(f.silenceThresholdDb * 10) / 10)) << ",\n"
    << in2 << "\"leadMs\": " << jsonNum(f.leadMs) << ",\n"
    << in2 << "\"tailMs\": " << jsonNum(f.tailMs) << "\n"
    << in << "},\n"
    << in << "\"loudness\": {\n"
    << in2 << "\"schema\": " << kSchema << ",\n"
    << in2 << "\"integratedLufs\": " << jsonNum(f.integratedLufs) << ",\n"
    << in2 << "\"truePeakDbtp\": " << jsonNum(f.truePeakDbtp) << ",\n"
    << in2 << "\"lraLu\": " << jsonNum(f.lraLu) << ",\n"
    << in2 << "\"plrDb\": " << jsonNum(f.plrDb) << ",\n"
    << in2 << "\"noiseFloorLufs\": " << jsonNum(f.noiseFloorLufs) << "\n"
    << in << "},\n"
    << in << "\"rhythm\": ";
  printRhythm(o, f.rhythm, in);
  o << ",\n" << in << "\"structure\": ";
  printStructure(o, f.structure, f.duration, in);
  if (opt.waveformBins > 0) {
    o << ",\n" << in << "\"waveform\": {\n"
      << in2 << "\"schema\": " << kSchema << ",\n"
      << in2 << "\"bins\": " << opt.waveformBins << ",\n"
      << in2 << "\"peaks\": [";
    for (size_t i = 0; i < f.waveform.size(); ++i) o << (i ? ", " : "") << f.waveform[i];
    o << "]\n" << in << "}";
  }
  if (opt.beats) {
    o << ",\n" << in << "\"beats\": [";
    for (size_t i = 0; i < f.ticks.size(); ++i) o << (i ? ", " : "") << jsonSeconds(f.ticks[i]);
    o << "]";
  }
  if (opt.downbeats) {
    o << ",\n" << in << "\"downbeatMeter\": ";
    if (f.downbeatMeter) o << *f.downbeatMeter;
    else o << "null";
    o << ",\n" << in << "\"downbeatIndexes\": ";
    if (f.downbeatIndexes) {
      o << "[";
      for (size_t i = 0; i < f.downbeatIndexes->size(); ++i)
        o << (i ? ", " : "") << (*f.downbeatIndexes)[i];
      o << "]";
    } else {
      o << "null";
    }
  }
  if (opt.onsets) {
    o << ",\n" << in << "\"onsets\": ";
    if (f.onsets) {
      // Strength 0..255 relative to the strongest onset, at least 1.
      Real top = 0;
      for (Real v : f.onsets->strengths) top = std::max(top, v);
      o << "{\"schema\": " << kSchema << ", \"timesMs\": [";
      for (size_t i = 0; i < f.onsets->times.size(); ++i)
        o << (i ? ", " : "") << std::lround(f.onsets->times[i] * 1000);
      o << "], \"strengths\": [";
      for (size_t i = 0; i < f.onsets->strengths.size(); ++i)
        o << (i ? ", " : "")
          << std::clamp(top > 0 ? std::lround(f.onsets->strengths[i] / top * 255) : 0L, 1L, 255L);
      o << "]}";
    } else {
      o << "null";
    }
  }
  if (opt.fingerprint) {
    o << ",\n" << in << "\"fingerprint\": ";
    if (f.fingerprint) {
      o << "{\n"
        << in2 << "\"schema\": " << kSchema << ",\n"
        << in2 << "\"algorithm\": \"chromaprint\",\n"
        << in2 << "\"version\": " << kFingerprintVersion << ",\n"
        << in2 << "\"durationSec\": " << jsonSeconds(f.fingerprintSeconds) << ",\n"
        << in2 << "\"value\": " << jsonString(*f.fingerprint) << "\n"
        << in << "}";
    } else {
      o << "null";
    }
  }
  o << "\n" << indent << "}";
}

void printError(std::ostream& o, const std::string& file, const std::string& error,
                const std::string& indent) {
  const std::string in = indent + "  ";
  o << indent << "{\n"
    << in << "\"schema\": " << kSchema << ",\n"
    << jsonFileMembers(file, in)
    << in << "\"error\": " << jsonString(error) << "\n"
    << indent << "}";
}

// The whole of `s` as a finite number, or nothing.
std::optional<double> parseNumber(const std::string& s) {
  try {
    size_t used = 0;
    const double v = std::stod(s, &used);
    if (used != s.size() || !std::isfinite(v)) return std::nullopt;
    return v;
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

void printVersion(std::ostream& o) {
  constexpr const char* kInfo[] = {FOLKSENTIA_VERSION_INFO};  // version, build date
  const auto keys = AlgorithmFactory::keys();
  const bool chromaprint = std::find(keys.begin(), keys.end(), "Chromaprinter") != keys.end();
  o << "folksentia " << kInfo[0] << "\n"
    << "built " << kInfo[1] << "\n"
    << "Essentia " << essentia::version << " (" << essentia::version_git_sha << ")\n"
    << "Chromaprint " << (chromaprint ? "yes" : "no") << "\n";
}

void usage(std::ostream& o) {
  o << "Usage: folksentia [options] FILE...\n"
       "\n"
       "Extract tempo, key, tuning, loudness and silence from audio files; prints JSON.\n"
       "The JSON layout is documented in README.md.\n"
       "\n"
       "Options:\n"
       "  -b, --beats            include beat positions (seconds)\n"
       "  -d, --downbeats        include downbeatIndexes (indexes into beats); implies --beats\n"
       "  -m, --meter N          beats per bar for --downbeats, 2..12 (default: from the\n"
       "                         measured bar, else 4)\n"
       "      --onsets           include note onsets (timesMs, strengths 0..255)\n"
       "  -w, --waveform[=BINS]  include BINS waveform peaks, 0..255 (default 150)\n"
       "  -p, --fingerprint      include a Chromaprint fingerprint of the first 120 s\n"
       "  -a, --array            print a JSON array even for a single file\n"
       "  -s, --silence-threshold DB|auto\n"
       "                         frame power (dBFS) below which a frame is silence (default -100);\n"
       "                         auto: relative to the track's noise floor and loudness\n"
       "  -f, --fast             use the faster 'degara' beat tracker\n"
       "  -r, --sample-rate HZ   analysis sample rate: 8000, 16000, 32000, 44100\n"
       "                         or 48000 (default 44100)\n"
       "  -V, --version          show version, build date and Essentia version\n"
       "  -h, --help             show this help\n";
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  bool showVersion = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") { usage(std::cout); return 0; }
    else if (a == "-V" || a == "--version") showVersion = true;
    else if (a == "-b" || a == "--beats") opt.beats = true;
    else if (a == "-d" || a == "--downbeats") { opt.downbeats = true; opt.beats = true; }
    else if (a == "-w" || a == "--waveform") opt.waveformBins = 150;
    else if (a.rfind("--waveform=", 0) == 0) {
      try {
        opt.waveformBins = std::stoi(a.substr(11));
      } catch (const std::exception&) {
        opt.waveformBins = 0;
      }
      if (opt.waveformBins < 1 || opt.waveformBins > 100000) {
        std::cerr << "folksentia: --waveform needs BINS between 1 and 100000\n";
        return 2;
      }
    }
    else if (a == "-p" || a == "--fingerprint") opt.fingerprint = true;
    else if (a == "--onsets") opt.onsets = true;
    else if (a == "-a" || a == "--array") opt.array = true;
    else if (a == "-s" || a == "--silence-threshold") {
      if (i + 1 < argc && std::string(argv[i + 1]) == "auto") {
        ++i;
        opt.silenceAuto = true;
        continue;
      }
      const auto db = i + 1 < argc ? parseNumber(argv[++i]) : std::nullopt;
      if (!db || *db < -150 || *db > 0) {
        std::cerr << "folksentia: --silence-threshold needs DB between -150 and 0, or auto\n";
        return 2;
      }
      opt.silenceThresholdDb = Real(*db);
      opt.silenceAuto = false;
    }
    else if (a == "-m" || a == "--meter") {
      const auto n = i + 1 < argc ? parseNumber(argv[++i]) : std::nullopt;
      if (!n || *n != std::floor(*n) || *n < 2 || *n > 12) {
        std::cerr << "folksentia: --meter needs N, a whole number of beats per bar from 2 to 12\n";
        return 2;
      }
      opt.meter = int(*n);
    }
    else if (a == "-f" || a == "--fast") opt.rhythmMethod = "degara";
    else if (a == "-r" || a == "--sample-rate") {
      const auto hz = i + 1 < argc ? parseNumber(argv[++i]) : std::nullopt;
      // The rates ReplayGain's EqualLoudness filter supports.
      constexpr double kRates[] = {8000, 16000, 32000, 44100, 48000};
      if (!hz || std::find(std::begin(kRates), std::end(kRates), *hz) == std::end(kRates)) {
        std::cerr << "folksentia: --sample-rate needs HZ of 8000, 16000, 32000, 44100 or 48000\n";
        return 2;
      }
      opt.sampleRate = Real(*hz);
    }
    else if (a == "--") { for (++i; i < argc; ++i) opt.files.push_back(argv[i]); }
    else if (!a.empty() && a[0] == '-') { std::cerr << "unknown option: " << a << "\n"; usage(std::cerr); return 2; }
    else opt.files.push_back(a);
  }
  if (opt.files.empty() && !showVersion) { usage(std::cerr); return 2; }

  essentia::warningLevelActive = false;
  essentia::infoLevelActive = false;
  essentia::init();

  if (showVersion) {
    printVersion(std::cout);
    essentia::shutdown();
    return 0;
  }

  if (opt.fingerprint) {
    const auto keys = AlgorithmFactory::keys();
    if (std::find(keys.begin(), keys.end(), "Chromaprinter") == keys.end()) {
      std::cerr << "folksentia: --fingerprint: Essentia was built without Chromaprint;\n"
                   "  install libchromaprint-dev and run scripts/build-essentia.sh again\n";
      essentia::shutdown();
      return 2;
    }
  }

  const bool many = opt.array || opt.files.size() > 1;
  std::cout << std::setprecision(6);
  if (many) std::cout << "[\n";
  int rc = 0;
  bool first = true;
  for (const auto& file : opt.files) {
    if (!first) std::cout << ",\n";
    first = false;
    const std::string indent = many ? "  " : "";
    try {
      Features f = analyze(file, opt);
      printFile(std::cout, file, f, opt, indent);
    } catch (const std::exception& e) {
      std::cerr << "folksentia: " << file << ": " << e.what() << "\n";
      printError(std::cout, file, e.what(), indent);
      rc = 1;
    }
  }
  std::cout << (many ? "\n]\n" : "\n");

  essentia::shutdown();
  return rc;
}
