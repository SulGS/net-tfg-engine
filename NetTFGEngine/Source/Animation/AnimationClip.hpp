#pragma once
// ANIMATION CLIP: keyframed values over time. One clip can hold any mix of
//   - bone tracks (translation / rotation / scale of a bone, by name): skeletal animation, from glTF;
//   - morph target weights (blend shapes), from glTF;
//   - float curves on PROPERTIES of the entity ("position.x", "color.a", "flipX"... see PropertyBinding.hpp): any
//     entity, 2D or 3D, from a .anim.json file or code;
//   - sprite frames (an index into the sprite's sheet, held until the next key): flipbook animation, from Aseprite;
//   - events: named markers that fire when playback passes them (footsteps, the frame a sword hits...).
// Clips are immutable once loaded and shared (std::shared_ptr<const AnimationClip>); an Animator plays them.

#include "AnimMath.hpp"
#include "Skeleton.hpp"
#include <memory>
#include <string>
#include <vector>

namespace Anim
{
    enum class Interpolation : uint8_t { Step, Linear, CubicSpline };

    // Keys over time. CubicSpline (glTF) stores 3 values per key: in-tangent, value, out-tangent.
    template <typename T>
    struct Track {
        std::vector<float> times;
        std::vector<T>     values;
        Interpolation      interpolation = Interpolation::Linear;
        bool Empty() const { return times.empty(); }
        T    Sample(float t) const;
    };

    struct BoneTrack {
        std::string      bone;
        Track<glm::vec3> translation;
        Track<glm::quat> rotation;
        Track<glm::vec3> scale;
    };

    // Morph target weights: `count` per key (glTF animates all of a mesh's weights together).
    struct WeightsTrack {
        int                mesh = 0;      // glTF mesh index: its targets are the AnimationSet's morph names from morphOffset on
        int                count = 0;
        std::vector<float> times;
        std::vector<float> values;        // times.size() * count (CubicSpline: * 3)
        Interpolation      interpolation = Interpolation::Linear;
        void Sample(float t, float* out) const;
    };

    struct FloatCurve {
        std::string  property;            // see PropertyBinding.hpp
        Track<float> track;
    };

    struct AnimationEvent {
        float       time = 0.0f;          // seconds into the clip
        std::string name;
        std::string stringValue;
        float       floatValue = 0.0f;
        int         intValue = 0;
    };

    class AnimationClip {
    public:
        std::string name;
        float       duration = 0.0f;      // seconds
        bool        loop = true;

        std::vector<BoneTrack>    bones;
        std::vector<WeightsTrack> morphs;
        std::vector<FloatCurve>   curves;
        Track<int>                frames;  // sprite frame indices (Step)
        std::vector<AnimationEvent> events; // sorted by time

        // The skeleton the bone tracks were made for (glTF clips): lets them play on another skeleton (retargeting,
        // see ClipBinding). Null for clips without bones.
        std::shared_ptr<const Skeleton> sourceSkeleton;
        // First index of each glTF mesh's morph targets in the source's list (AnimationSet::morphNames).
        std::vector<int> morphOffsets;
        std::vector<std::string> morphNames;

        // Duration from the keys (call after filling them).
        void ComputeDuration();
        void SortEvents();
    };

    using ClipPtr = std::shared_ptr<const AnimationClip>;

    // ---- Track sampling ----------------------------------------------------------------------------------------------
    namespace Detail
    {
        // Index of the key at or before t, and the fraction to the next one.
        inline void Locate(const std::vector<float>& times, float t, size_t& i, float& f)
        {
            if (times.size() <= 1 || t <= times.front()) { i = 0; f = 0.0f; return; }
            if (t >= times.back()) { i = times.size() - 1; f = 0.0f; return; }
            size_t lo = 0, hi = times.size() - 1;
            while (hi - lo > 1) {
                const size_t mid = (lo + hi) / 2;
                if (times[mid] <= t) lo = mid; else hi = mid;
            }
            i = lo;
            const float span = times[lo + 1] - times[lo];
            f = span > 0.0f ? (t - times[lo]) / span : 0.0f;
        }

        template <typename T> T Lerp(const T& a, const T& b, float f) { return a + (b - a) * f; }
        inline glm::quat Lerp(const glm::quat& a, const glm::quat& b, float f) { return Slerp(a, b, f); }
        inline int Lerp(const int& a, const int&, float) { return a; }

        template <typename T> T Normalize(const T& v) { return v; }
        inline glm::quat Normalize(const glm::quat& q) { return glm::normalize(q); }

        // Hermite spline (glTF CubicSpline): p0, m0 out-tangent of key i, p1, m1 in-tangent of key i+1.
        template <typename T>
        T Hermite(const T& p0, const T& m0, const T& p1, const T& m1, float f, float span)
        {
            const float f2 = f * f, f3 = f2 * f;
            return p0 * (2.0f * f3 - 3.0f * f2 + 1.0f) + m0 * (span * (f3 - 2.0f * f2 + f))
                 + p1 * (-2.0f * f3 + 3.0f * f2) + m1 * (span * (f3 - f2));
        }
        inline int Hermite(const int& p0, const int&, const int&, const int&, float, float) { return p0; }
    }

    template <typename T>
    T Track<T>::Sample(float t) const
    {
        if (times.empty()) return T{};
        size_t i;
        float f;
        Detail::Locate(times, t, i, f);
        if (interpolation == Interpolation::CubicSpline) {
            if (values.size() < times.size() * 3) return T{};
            if (f == 0.0f || i + 1 >= times.size()) return values[i * 3 + 1];
            const float span = times[i + 1] - times[i];
            return Detail::Normalize(Detail::Hermite(values[i * 3 + 1], values[i * 3 + 2], values[(i + 1) * 3 + 1], values[(i + 1) * 3], f, span));
        }
        if (values.size() < times.size()) return T{};
        if (interpolation == Interpolation::Step || f == 0.0f || i + 1 >= times.size()) return values[i];
        return Detail::Lerp(values[i], values[i + 1], f);
    }
}
