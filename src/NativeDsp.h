#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace soundee {
// Four polyphase, Blackman-windowed sinc reconstructions. State spans packets;
// the original samples are included so reconstruction never hides sample overs.
class TruePeakDetector {
public:
    static constexpr int taps = 64, phases = 4;
    TruePeakDetector() {
        for (int p = 0; p < phases; ++p) {
            double sum = 0;
            for (int k = 0; k < taps; ++k) {
                const double x = k - (31.0 + p / 4.0);
                const double sinc = std::abs(x) < 1e-12 ? 1 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
                const double window = .42 - .5 * std::cos(2 * std::numbers::pi * k / (taps - 1))
                    + .08 * std::cos(4 * std::numbers::pi * k / (taps - 1));
                coefficients[p][k] = sinc * window; sum += coefficients[p][k];
            }
            for (auto& c : coefficients[p]) c /= sum;
        }
    }
    double push(double value) noexcept {
        if (!std::isfinite(value)) value = 0;
        history[position] = value;
        double peak = std::abs(value);
        for (int p = 0; p < phases; ++p) {
            double reconstructed = 0;
            for (int k = 0; k < taps; ++k) reconstructed += coefficients[p][k] * history[(position - k + taps) % taps];
            peak = std::max(peak, std::abs(reconstructed));
        }
        position = (position + 1) % taps; return peak;
    }
    void reset() noexcept { history.fill(0); position = 0; }
private:
    std::array<std::array<double, taps>, phases> coefficients{};
    std::array<double, taps> history{};
    int position = 0;
};

// Stereo-linked, true-peak-aware lookahead limiter. It has a sample ceiling;
// the reconstruction guard reduces inter-sample overs without claiming a
// certified true-peak ceiling for every downstream reconstruction filter.
//
// Gain computer: the required gain is min-filtered over the lookahead window,
// released exponentially, then box-averaged over `ramp` samples. Every value
// in the averaging window was computed with a window that already contained
// the peak now leaving the delay line, so the average never exceeds the gain
// that peak requires: gain reduction ramps in smoothly instead of stepping.
class LookaheadLimiter {
public:
    void prepare(double sampleRate, double ceilingDb) noexcept {
        rate = std::clamp(sampleRate, 8000., 768000.);
        ramp = static_cast<int>(std::ceil(rate * .005));
        delay = ramp + TruePeakDetector::taps;
        ceiling = std::pow(10., std::clamp(ceilingDb, -12., 0.) / 20.);
        target = ceiling * std::pow(10., -.5 / 20.);
        release = 1 - std::exp(-1. / (.1 * rate)); reset();
    }
    void reset() noexcept {
        for (auto& channel : audio) channel.fill(0);
        for (auto& detector : detectors) detector.reset();
        head = tail = time = 0; gain = applied = 1;
        smoothing.fill(unity); smoothingSum = unity * static_cast<uint64_t>(ramp);
    }
    int latency() const noexcept { return delay; }
    double reductionDb() const noexcept { return -20 * std::log10(std::max(1e-12, applied)); }
    std::array<float, 2> process(float left, float right) noexcept {
        const std::array<double, 2> input {std::isfinite(left) ? left : 0., std::isfinite(right) ? right : 0.};
        const double peak = std::max(detectors[0].push(input[0]), detectors[1].push(input[1]));
        while (head != tail && maxima[(tail - 1) % capacity].value <= peak) --tail;
        maxima[tail++ % capacity] = {time, peak};
        while (head != tail && maxima[head % capacity].at + static_cast<uint64_t>(delay) < time) ++head;
        const double wanted = std::min(1., target / std::max(1e-12, maxima[head % capacity].value));
        gain = std::min(wanted, gain + release * (1 - gain));
        // Exact fixed-point running sum: no floating-point drift over long sessions.
        const auto quantized = static_cast<uint64_t>(gain * static_cast<double>(unity));
        auto& slot = smoothing[time % static_cast<uint64_t>(ramp)];
        smoothingSum += quantized; smoothingSum -= slot; slot = quantized;
        applied = static_cast<double>(smoothingSum) / (static_cast<double>(unity) * ramp);
        std::array<float, 2> output{};
        for (size_t c = 0; c < 2; ++c) {
            const auto index = time % capacity;
            const double delayed = time >= static_cast<uint64_t>(delay) ? audio[c][(time - delay) % capacity] : 0;
            audio[c][index] = input[c];
            output[c] = static_cast<float>(std::clamp(delayed * applied, -ceiling, ceiling));
        }
        ++time; return output;
    }
private:
    static constexpr size_t capacity = 4096;
    static constexpr uint64_t unity = uint64_t {1} << 40;
    struct Maximum { uint64_t at = 0; double value = 0; };
    std::array<uint64_t, capacity> smoothing{};
    uint64_t smoothingSum = 0;
    int ramp = 240;
    std::array<std::array<double, capacity>, 2> audio{};
    std::array<Maximum, capacity> maxima{};
    std::array<TruePeakDetector, 2> detectors;
    uint64_t head = 0, tail = 0, time = 0;
    int delay = 304;
    double rate = 48000, ceiling = .89125, target = .8414, release = .0002, gain = 1, applied = 1;
};
}
