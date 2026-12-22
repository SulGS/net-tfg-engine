#include "AnimationClip.hpp"
#include <algorithm>

namespace Anim
{
void WeightsTrack::Sample(float t, float* out) const
{
    for (int k = 0; k < count; ++k) out[k] = 0.0f;
    if (times.empty() || count <= 0) return;
    size_t i;
    float f;
    Detail::Locate(times, t, i, f);
    const size_t n = static_cast<size_t>(count);
    if (interpolation == Interpolation::CubicSpline) {
        if (values.size() < times.size() * 3 * n) return;
        // Per key: n in-tangents, n values, n out-tangents.
        auto at = [&](size_t key, size_t part, size_t k) { return values[(key * 3 + part) * n + k]; };
        const bool last = f == 0.0f || i + 1 >= times.size();
        const float span = last ? 0.0f : times[i + 1] - times[i];
        for (size_t k = 0; k < n; ++k)
            out[k] = last ? at(i, 1, k) : Detail::Hermite(at(i, 1, k), at(i, 2, k), at(i + 1, 1, k), at(i + 1, 0, k), f, span);
        return;
    }
    if (values.size() < times.size() * n) return;
    const bool hold = interpolation == Interpolation::Step || f == 0.0f || i + 1 >= times.size();
    for (size_t k = 0; k < n; ++k)
        out[k] = hold ? values[i * n + k] : values[i * n + k] + (values[(i + 1) * n + k] - values[i * n + k]) * f;
}

void AnimationClip::ComputeDuration()
{
    float d = 0.0f;
    auto take = [&](const std::vector<float>& times) { if (!times.empty()) d = std::max(d, times.back()); };
    for (const BoneTrack& b : bones) { take(b.translation.times); take(b.rotation.times); take(b.scale.times); }
    for (const WeightsTrack& w : morphs) take(w.times);
    for (const FloatCurve& c : curves) take(c.track.times);
    take(frames.times);
    for (const AnimationEvent& e : events) d = std::max(d, e.time);
    duration = std::max(duration, d);
}

void AnimationClip::SortEvents()
{
    std::stable_sort(events.begin(), events.end(), [](const AnimationEvent& a, const AnimationEvent& b) { return a.time < b.time; });
}
}
