#pragma once
// The values animation works with: a bone's local transform as translation / rotation / scale (TRS), so poses blend
// properly (rotations through quaternions, not matrices), and the small helpers every other file uses.

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <vector>

namespace Anim
{
    struct BoneTransform {
        glm::vec3 t{ 0.0f };
        glm::quat r{ 1.0f, 0.0f, 0.0f, 0.0f };
        glm::vec3 s{ 1.0f };

        glm::mat4 Matrix() const
        {
            glm::mat4 m = glm::mat4_cast(r);
            m[0] *= s.x;
            m[1] *= s.y;
            m[2] *= s.z;
            m[3] = glm::vec4(t, 1.0f);
            return m;
        }
    };

    // Shortest-path normalized lerp: what blending many poses needs (commutative, cheap); slerp where accuracy matters.
    inline glm::quat Nlerp(const glm::quat& a, const glm::quat& b, float w)
    {
        const glm::quat bb = glm::dot(a, b) < 0.0f ? -b : b;
        return glm::normalize(a * (1.0f - w) + bb * w);
    }

    inline glm::quat Slerp(const glm::quat& a, const glm::quat& b, float w)
    {
        return glm::slerp(a, glm::dot(a, b) < 0.0f ? -b : b, w);
    }

    inline BoneTransform Blend(const BoneTransform& a, const BoneTransform& b, float w)
    {
        BoneTransform o;
        o.t = glm::mix(a.t, b.t, w);
        o.r = Slerp(a.r, b.r, w);
        o.s = glm::mix(a.s, b.s, w);
        return o;
    }

    // `delta` is (pose - reference) in the additive sense: applied on top of `base` with a weight.
    inline BoneTransform MakeAdditive(const BoneTransform& pose, const BoneTransform& reference)
    {
        BoneTransform d;
        d.t = pose.t - reference.t;
        d.r = glm::normalize(glm::inverse(reference.r) * pose.r);
        d.s = pose.s / glm::max(reference.s, glm::vec3(1e-6f));
        return d;
    }

    inline BoneTransform ApplyAdditive(const BoneTransform& base, const BoneTransform& delta, float w)
    {
        BoneTransform o;
        o.t = base.t + delta.t * w;
        o.r = glm::normalize(base.r * Slerp(glm::quat(1.0f, 0.0f, 0.0f, 0.0f), delta.r, w));
        o.s = base.s * glm::mix(glm::vec3(1.0f), delta.s, w);
        return o;
    }

    // Matrix -> TRS (no shear).
    inline BoneTransform Decompose(const glm::mat4& m)
    {
        BoneTransform o;
        o.t = glm::vec3(m[3]);
        glm::vec3 c0(m[0]), c1(m[1]), c2(m[2]);
        o.s = glm::vec3(glm::length(c0), glm::length(c1), glm::length(c2));
        if (glm::dot(glm::cross(c0, c1), c2) < 0.0f) o.s.x = -o.s.x;
        glm::mat3 r(c0 / (o.s.x != 0.0f ? o.s.x : 1.0f), c1 / (o.s.y != 0.0f ? o.s.y : 1.0f), c2 / (o.s.z != 0.0f ? o.s.z : 1.0f));
        o.r = glm::normalize(glm::quat_cast(r));
        return o;
    }

    // Rotation that turns direction `from` into `to` (both normalized), the shortest way.
    inline glm::quat FromTo(const glm::vec3& from, const glm::vec3& to)
    {
        const float d = glm::dot(from, to);
        if (d >= 0.999999f) return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        if (d <= -0.999999f) {
            glm::vec3 axis = glm::cross(glm::vec3(1.0f, 0.0f, 0.0f), from);
            if (glm::dot(axis, axis) < 1e-6f) axis = glm::cross(glm::vec3(0.0f, 1.0f, 0.0f), from);
            return glm::angleAxis(glm::pi<float>(), glm::normalize(axis));
        }
        const glm::vec3 c = glm::cross(from, to);
        return glm::normalize(glm::quat(1.0f + d, c.x, c.y, c.z));
    }

    // The rotation of `q` about `axis` (twist) and the rest (swing): q = swing * twist.
    inline void SwingTwist(const glm::quat& q, const glm::vec3& axis, glm::quat& swing, glm::quat& twist)
    {
        const glm::vec3 v(q.x, q.y, q.z);
        const glm::vec3 p = axis * glm::dot(v, axis);
        twist = glm::quat(q.w, p.x, p.y, p.z);
        const float len = glm::length(twist);
        twist = len > 1e-6f ? twist / len : glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        swing = q * glm::inverse(twist);
    }

    inline float AngleOf(const glm::quat& q) { return 2.0f * std::acos(glm::clamp(std::abs(q.w), 0.0f, 1.0f)); }

    // The same rotation, at most `maxAngle` radians.
    inline glm::quat ClampAngle(const glm::quat& q, float maxAngle)
    {
        const float a = AngleOf(q);
        if (a <= maxAngle || a < 1e-6f) return q;
        return Slerp(glm::quat(1.0f, 0.0f, 0.0f, 0.0f), q, maxAngle / a);
    }
}
