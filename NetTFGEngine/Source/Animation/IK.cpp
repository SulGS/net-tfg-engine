#include "IK.hpp"
#include <algorithm>
#include <cmath>

namespace Anim::IK
{
namespace
{
    constexpr float kEps = 1e-6f;

    glm::vec3 SafeNormalize(const glm::vec3& v, const glm::vec3& fallback = glm::vec3(0.0f, 1.0f, 0.0f))
    {
        const float l = glm::length(v);
        return l > kEps ? v / l : fallback;
    }

    glm::vec3 AnyPerpendicular(const glm::vec3& v)
    {
        const glm::vec3 a = std::abs(v.x) < 0.9f ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);
        return SafeNormalize(glm::cross(v, a));
    }

    float AngleBetween(const glm::vec3& a, const glm::vec3& b)
    {
        return std::acos(std::clamp(glm::dot(a, b), -1.0f, 1.0f));
    }

    // Model-space rotation of a bone in the rest pose.
    glm::quat RestModelRotation(const Skeleton& s, int b)
    {
        glm::quat r(1, 0, 0, 0);
        for (int i = b; i >= 0; i = s.bones[i].parent) r = s.bones[i].rest.r * r;
        return glm::normalize(r);
    }

    // Gaussian elimination with partial pivoting: solves A x = b in place (A is n x n, row-major). False if singular.
    bool Solve(std::vector<float>& A, std::vector<float>& b, int n)
    {
        for (int col = 0; col < n; ++col) {
            int pivot = col;
            for (int r = col + 1; r < n; ++r) if (std::abs(A[r * n + col]) > std::abs(A[pivot * n + col])) pivot = r;
            if (std::abs(A[pivot * n + col]) < 1e-12f) return false;
            if (pivot != col) {
                for (int k = 0; k < n; ++k) std::swap(A[col * n + k], A[pivot * n + k]);
                std::swap(b[col], b[pivot]);
            }
            for (int r = col + 1; r < n; ++r) {
                const float f = A[r * n + col] / A[col * n + col];
                if (f == 0.0f) continue;
                for (int k = col; k < n; ++k) A[r * n + k] -= f * A[col * n + k];
                b[r] -= f * b[col];
            }
        }
        for (int r = n - 1; r >= 0; --r) {
            float s = b[r];
            for (int k = r + 1; k < n; ++k) s -= A[r * n + k] * b[k];
            b[r] = s / A[r * n + r];
        }
        return true;
    }

    bool IsAncestorOrSelf(const Skeleton& s, int ancestor, int bone)
    {
        for (int b = bone; b >= 0; b = s.bones[b].parent) if (b == ancestor) return true;
        return false;
    }
}

void Pose::Update(int fromBone)
{
    const int n = skeleton.BoneCount();
    model.resize(n);
    for (int i = std::max(fromBone, 0); i < n; ++i) {
        const glm::mat4 l = local[i].Matrix();
        const int p = skeleton.bones[i].parent;
        model[i] = p >= 0 ? model[p] * l : l;
    }
}

glm::quat Pose::Rotation(int b) const
{
    const glm::mat4& m = model[b];
    return glm::normalize(glm::quat_cast(glm::mat3(SafeNormalize(glm::vec3(m[0]), glm::vec3(1, 0, 0)),
        SafeNormalize(glm::vec3(m[1])), SafeNormalize(glm::vec3(m[2]), glm::vec3(0, 0, 1)))));
}

void Pose::SetModelRotation(int b, const glm::quat& r, bool update)
{
    const int p = skeleton.bones[b].parent;
    const glm::quat parent = p >= 0 ? Rotation(p) : glm::quat(1, 0, 0, 0);
    local[b].r = glm::normalize(glm::inverse(parent) * r);
    if (update) Update(b);
}

void Pose::RotateModel(int b, const glm::quat& q, bool update)
{
    SetModelRotation(b, glm::normalize(q * Rotation(b)), update);
}

// ---- Two bones -----------------------------------------------------------------------------------------------------
// Where the middle joint must be follows from the triangle (both lengths and the distance to the target) and the pole
// (which side it bends to). Each bone then turns the SHORTEST way to point at its new end: no turn about the limb's own
// axis ever happens, so a limb that straightens and bends again (a leg in every step) never twists. (Holden's angle
// method, used before, swung the whole limb up to half a turn about that axis whenever the bend crossed straight.)
void TwoBone(Pose& P, int a, int b, int c, const glm::vec3& target_, const glm::vec3* pole, float weight,
    const glm::quat* endRotation, float rotationWeight, float softness, bool keepEndRotation)
{
    if (weight <= 0.0f || a < 0 || b < 0 || c < 0) return;
    const glm::quat la = P.local[a].r, lb = P.local[b].r;
    const glm::quat endBefore = P.Rotation(c);   // its orientation as it came in (the animation's, here)

    const glm::vec3 pa = P.Position(a), pb = P.Position(b), pc = P.Position(c);
    const float lab = glm::length(pb - pa), lcb = glm::length(pc - pb);
    if (lab < kEps || lcb < kEps) return;

    // Soft reach: past (1 - softness) of the full length the reach grows ever slower towards it, so the limb never
    // snaps straight as the target moves in and out of reach. Also where the animation itself has the limb almost
    // straight (most walks put the foot down so): the knee stays a little bent there, so a foot lifted a couple of cm
    // (a stone) bends it a little more instead of ~20 degrees at once from straight.
    glm::vec3 target = target_;
    if (softness > 0.0f) {
        const float full = lab + lcb, soft = softness * full, start = full - soft;
        const glm::vec3 d = target - pa;
        const float dist = glm::length(d);
        if (dist > start && dist > kEps) target = pa + d * ((start + soft * (1.0f - std::exp(-(dist - start) / soft))) / dist);
    }

    const glm::vec3 along = SafeNormalize(target - pa, SafeNormalize(pc - pa));
    const float dist = std::clamp(glm::length(target - pa), std::abs(lab - lcb) + 1e-4f, lab + lcb - 1e-4f);
    // The side the middle joint goes to: towards the pole, or where it is now.
    glm::vec3 side = (pole ? *pole : pb) - pa;
    side -= along * glm::dot(side, along);
    if (glm::length(side) < 1e-5f * lab) { side = pb - pa; side -= along * glm::dot(side, along); }
    side = glm::length(side) > 1e-6f * lab ? glm::normalize(side) : AnyPerpendicular(along);
    const float cosA = std::clamp((lab * lab + dist * dist - lcb * lcb) / (2.0f * lab * dist), -1.0f, 1.0f);
    const float sinA = std::sqrt(std::max(0.0f, 1.0f - cosA * cosA));
    const glm::vec3 knee = pa + along * (cosA * lab) + side * (sinA * lab);
    const glm::vec3 end = pa + along * dist;

    P.RotateModel(a, FromTo(SafeNormalize(pb - pa), SafeNormalize(knee - pa)));
    const glm::vec3 nb = P.Position(b), nc = P.Position(c);
    P.RotateModel(b, FromTo(SafeNormalize(nc - nb), SafeNormalize(end - nb)));

    if (weight < 1.0f) {
        P.local[a].r = Slerp(la, P.local[a].r, weight);
        P.local[b].r = Slerp(lb, P.local[b].r, weight);
        P.Update(a);
    }
    // The end bone: towards a target rotation, or kept as it was (else it would tilt with the lower bone).
    const float rw = endRotation ? std::min(rotationWeight * weight, 1.0f) : 0.0f;
    if (keepEndRotation || rw > 0.0f) {
        glm::quat r = keepEndRotation ? Slerp(P.Rotation(c), endBefore, weight) : P.Rotation(c);
        if (rw > 0.0f) r = Slerp(r, *endRotation, rw);
        P.SetModelRotation(c, r);
    }
}

// ---- Look at -------------------------------------------------------------------------------------------------------
void LookAt(Pose& P, const std::vector<std::pair<int, float>>& chain, const glm::vec3& target, const glm::vec3& restForward,
    float maxAngle, float weight)
{
    if (weight <= 0.0f || chain.empty()) return;
    const int head = chain.back().first;
    if (head < 0) return;
    // Where the head looks, in its own space: the character's forward in the rest pose.
    const glm::vec3 fwdLocal = glm::inverse(RestModelRotation(P.skeleton, head)) * SafeNormalize(restForward, glm::vec3(0, 0, 1));

    // The animated gaze, and where it should end up: towards the target, at most maxAngle away, scaled by the weight.
    const glm::vec3 animated = SafeNormalize(P.Rotation(head) * fwdLocal);
    const glm::vec3 toTarget = SafeNormalize(target - P.Position(head), animated);
    glm::quat full = FromTo(animated, toTarget);
    full = ClampAngle(full, maxAngle);
    const glm::vec3 goal = Slerp(glm::quat(1, 0, 0, 0), full, std::clamp(weight, 0.0f, 1.0f)) * animated;

    for (const auto& [bone, share] : chain) {
        if (bone < 0 || share <= 0.0f) continue;
        const glm::vec3 now = SafeNormalize(P.Rotation(head) * fwdLocal);
        const glm::quat q = FromTo(now, SafeNormalize(goal));
        P.RotateModel(bone, Slerp(glm::quat(1, 0, 0, 0), q, std::min(share, 1.0f)));
    }
}

// ---- Chains --------------------------------------------------------------------------------------------------------
void Chain(Pose& P, const std::vector<int>& bones, const glm::vec3& target, ChainIK::Solver solver, int iterations,
    float tolerance, float maxBend, float weight)
{
    const int n = static_cast<int>(bones.size());
    if (weight <= 0.0f || n < 2) return;
    for (int b : bones) if (b < 0) return;
    std::vector<glm::quat> saved(n);
    for (int i = 0; i < n; ++i) saved[i] = P.local[bones[i]].r;

    if (solver == ChainIK::Solver::CCD) {
        for (int it = 0; it < iterations; ++it) {
            for (int i = n - 2; i >= 0; --i) {
                const glm::vec3 pi = P.Position(bones[i]);
                const glm::vec3 tip = P.Position(bones[n - 1]);
                const glm::vec3 from = SafeNormalize(tip - pi), to = SafeNormalize(target - pi, from);
                P.RotateModel(bones[i], ClampAngle(FromTo(from, to), maxBend));
            }
            if (glm::length(P.Position(bones[n - 1]) - target) < tolerance) break;
        }
    }
    else {
        std::vector<glm::vec3> p(n);
        std::vector<float> d(n - 1);
        for (int i = 0; i < n; ++i) p[i] = P.Position(bones[i]);
        float total = 0.0f;
        for (int i = 0; i + 1 < n; ++i) { d[i] = glm::length(p[i + 1] - p[i]); total += d[i]; }
        const glm::vec3 root = p[0];
        // Direction the chain comes from: the root's parent towards the root (or the first segment).
        const int parent = P.skeleton.bones[bones[0]].parent;
        const glm::vec3 baseDir = parent >= 0 ? SafeNormalize(root - P.Position(parent), SafeNormalize(p[1] - p[0])) : SafeNormalize(p[1] - p[0]);
        auto constrain = [&](int i, const glm::vec3& dir) {
            const glm::vec3 prev = i > 0 ? SafeNormalize(p[i] - p[i - 1], baseDir) : baseDir;
            const float a = AngleBetween(prev, dir);
            if (a <= maxBend || a < 1e-5f) return dir;
            return SafeNormalize(Slerp(glm::quat(1, 0, 0, 0), FromTo(prev, dir), maxBend / a) * prev);
        };
        if (glm::length(target - root) >= total) {
            for (int i = 0; i + 1 < n; ++i) p[i + 1] = p[i] + constrain(i, SafeNormalize(target - p[i])) * d[i];
        }
        else {
            for (int it = 0; it < iterations; ++it) {
                p[n - 1] = target;
                for (int i = n - 2; i >= 0; --i) p[i] = p[i + 1] + SafeNormalize(p[i] - p[i + 1]) * d[i];
                p[0] = root;
                for (int i = 0; i + 1 < n; ++i) p[i + 1] = p[i] + constrain(i, SafeNormalize(p[i + 1] - p[i])) * d[i];
                if (glm::length(p[n - 1] - target) < tolerance) break;
            }
        }
        for (int i = 0; i + 1 < n; ++i) {
            const glm::vec3 cur = SafeNormalize(P.Position(bones[i + 1]) - P.Position(bones[i]));
            const glm::vec3 want = SafeNormalize(p[i + 1] - p[i], cur);
            P.RotateModel(bones[i], FromTo(cur, want));
        }
    }

    if (weight < 1.0f) {
        for (int i = 0; i < n; ++i) P.local[bones[i]].r = Slerp(saved[i], P.local[bones[i]].r, weight);
        P.Update(bones[0]);
    }
}

// ---- Full body -----------------------------------------------------------------------------------------------------
// Damped least squares over the body's joints (hips position and rotation, spine, neck, clavicles): the hips and head
// effectors pull their bones, and each limb effector pulls its limb's root until the target is within the limb's reach.
// Then every limb is solved exactly with the two-bone solver, keeping the animation's bend unless a bend goal is given.
void FullBody(Pose& P, const FullBodyGoals& g, int iterations, float spineStiffness, float weight, float softness)
{
    const Skeleton& S = P.skeleton;
    if (weight <= 0.0f || !S.IsHumanoid()) return;
    const int hips = S.Human(HumanBone::Hips);
    const std::vector<BoneTransform> original = P.local;
    std::vector<glm::mat4> originalModel;
    S.ModelMatrices(original, originalModel);

    struct Limb { int root, mid, end; };
    const Limb limbs[4] = {
        { S.Human(HumanBone::LeftUpperArm),  S.Human(HumanBone::LeftLowerArm),  S.Human(HumanBone::LeftHand) },
        { S.Human(HumanBone::RightUpperArm), S.Human(HumanBone::RightLowerArm), S.Human(HumanBone::RightHand) },
        { S.Human(HumanBone::LeftUpperLeg),  S.Human(HumanBone::LeftLowerLeg),  S.Human(HumanBone::LeftFoot) },
        { S.Human(HumanBone::RightUpperLeg), S.Human(HumanBone::RightLowerLeg), S.Human(HumanBone::RightFoot) },
    };
    float reach[4];
    for (int l = 0; l < 4; ++l)
        reach[l] = 0.999f * (glm::length(P.Position(limbs[l].mid) - P.Position(limbs[l].root))
                           + glm::length(P.Position(limbs[l].end) - P.Position(limbs[l].mid)));
    const float L = std::max(reach[2], 1e-3f);   // leg length: the body's scale

    // Joints the body solve turns, with how freely (column weights).
    struct Joint { int bone; float mobility; };
    std::vector<Joint> joints;
    const float spineFree = std::clamp(1.0f - spineStiffness, 0.05f, 1.0f);
    joints.push_back({ hips, 0.5f * spineFree + 0.1f });
    for (HumanBone h : { HumanBone::Spine, HumanBone::Chest, HumanBone::UpperChest })
        if (S.Human(h) >= 0) joints.push_back({ S.Human(h), spineFree });
    if (S.Human(HumanBone::Neck) >= 0) joints.push_back({ S.Human(HumanBone::Neck), 0.5f * spineFree });
    for (HumanBone h : { HumanBone::LeftShoulder, HumanBone::RightShoulder })
        if (S.Human(h) >= 0) joints.push_back({ S.Human(h), 0.35f });
    const float hipsTranslationMobility = 1.0f;

    // Effector rows: (bone whose position is driven, error vector, weight).
    struct Row { int bone; glm::vec3 error; float w; };
    std::vector<Row> rows;
    const int cols = 3 + 3 * static_cast<int>(joints.size());
    std::vector<float> J, A, e, colW(cols);
    for (int k = 0; k < 3; ++k) colW[k] = hipsTranslationMobility;
    for (size_t j = 0; j < joints.size(); ++j) for (int k = 0; k < 3; ++k) colW[3 + 3 * j + k] = joints[j].mobility * L;
    const float lambda = 0.05f * L;
    const float maxStep = 0.25f * L;

    // Hips rotation goal first: it reorients everything above.
    if (g.rotation[0] && g.rotationWeight[0] > 0.0f)
        P.SetModelRotation(hips, Slerp(P.Rotation(hips), *g.rotation[0], std::min(g.rotationWeight[0], 1.0f)));

    for (int it = 0; it < iterations; ++it) {
        rows.clear();
        auto addRow = [&](int bone, glm::vec3 err, float w) {
            const float len = glm::length(err);
            if (len > maxStep) err *= maxStep / len;
            rows.push_back({ bone, err, w });
        };
        if (g.position[0] && g.positionWeight[0] > 0.0f) addRow(hips, *g.position[0] - P.Position(hips), g.positionWeight[0]);
        if (g.position[1] && g.positionWeight[1] > 0.0f) addRow(S.Human(HumanBone::Head), *g.position[1] - P.Position(S.Human(HumanBone::Head)), g.positionWeight[1]);
        for (int l = 0; l < 4; ++l) {
            const int ei = 2 + l;
            if (!g.position[ei] || g.positionWeight[ei] <= 0.0f) continue;
            const glm::vec3 root = P.Position(limbs[l].root);
            const glm::vec3 d = *g.position[ei] - root;
            const float dist = glm::length(d);
            const glm::vec3 err = dist > reach[l] ? d * (1.0f - reach[l] / dist) : glm::vec3(0.0f);
            addRow(limbs[l].root, err, g.positionWeight[ei] * std::max(g.pull[ei], 0.0f));
        }
        if (rows.empty()) break;
        float errSum = 0.0f;
        for (const Row& r : rows) errSum += glm::length(r.error) * r.w;
        if (errSum < 1e-4f * L) break;

        // Jacobian (3 rows per effector, scaled by its weight) and the damped normal equations.
        const int m = 3 * static_cast<int>(rows.size());
        J.assign(static_cast<size_t>(m) * cols, 0.0f);
        e.assign(m, 0.0f);
        for (size_t r = 0; r < rows.size(); ++r) {
            const Row& row = rows[r];
            const glm::vec3 pe = P.Position(row.bone);
            for (int k = 0; k < 3; ++k) {
                e[r * 3 + k] = row.error[k] * row.w;
                J[(r * 3 + k) * cols + k] = row.w;   // hips translation moves every effector alike
            }
            for (size_t j = 0; j < joints.size(); ++j) {
                if (!IsAncestorOrSelf(S, joints[j].bone, row.bone)) continue;
                const glm::vec3 pj = P.Position(joints[j].bone);
                for (int axis = 0; axis < 3; ++axis) {
                    glm::vec3 u(0.0f);
                    u[axis] = 1.0f;
                    const glm::vec3 dp = glm::cross(u, pe - pj);
                    for (int k = 0; k < 3; ++k) J[(r * 3 + k) * cols + 3 + 3 * j + axis] = dp[k] * row.w;
                }
            }
        }
        A.assign(static_cast<size_t>(m) * m, 0.0f);
        for (int r1 = 0; r1 < m; ++r1)
            for (int r2 = r1; r2 < m; ++r2) {
                float s = 0.0f;
                for (int c = 0; c < cols; ++c) s += J[r1 * cols + c] * colW[c] * colW[c] * J[r2 * cols + c];
                A[r1 * m + r2] = A[r2 * m + r1] = s;
            }
        for (int r = 0; r < m; ++r) A[r * m + r] += lambda * lambda;
        if (!Solve(A, e, m)) break;
        std::vector<float> delta(cols, 0.0f);
        for (int c = 0; c < cols; ++c) {
            float s = 0.0f;
            for (int r = 0; r < m; ++r) s += J[r * cols + c] * e[r];
            delta[c] = colW[c] * colW[c] * s;
        }

        // Apply: hips position (through its parent's space), then each joint's turn, parents first.
        const int hp = S.bones[hips].parent;
        const glm::vec3 dHips(delta[0], delta[1], delta[2]);
        P.local[hips].t += hp >= 0 ? glm::vec3(glm::inverse(P.model[hp]) * glm::vec4(dHips, 0.0f)) : dHips;
        P.Update(hips);
        for (size_t j = 0; j < joints.size(); ++j) {
            const glm::vec3 w(delta[3 + 3 * j], delta[4 + 3 * j], delta[5 + 3 * j]);
            const float angle = glm::length(w);
            if (angle > 1e-6f) P.RotateModel(joints[j].bone, glm::angleAxis(std::min(angle, 0.5f), w / angle));
        }
    }

    // Where the character faces: across its hips (left leg to right leg) crossed with its up (hips to head). Defined for
    // any humanoid in any pose; the feet are not (on some rigs the "toe" joint sits under the ankle, and heel -> toe
    // points down, its level part flipping sign from frame to frame).
    glm::vec3 forward;
    {
        const glm::vec3 up = SafeNormalize(P.Position(S.Human(HumanBone::Head)) - P.Position(hips), glm::vec3(0, 1, 0));
        const glm::vec3 across = P.Position(S.Human(HumanBone::LeftUpperLeg)) - P.Position(S.Human(HumanBone::RightUpperLeg));
        forward = SafeNormalize(glm::cross(across, up), glm::vec3(0, 0, 1));
    }

    // Limbs, exactly, bending as the animation does unless told otherwise.
    for (int l = 0; l < 4; ++l) {
        const int ei = 2 + l;
        if (!g.position[ei] || g.positionWeight[ei] <= 0.0f) {
            if (g.rotation[ei] && g.rotationWeight[ei] > 0.0f)
                P.SetModelRotation(limbs[l].end, Slerp(P.Rotation(limbs[l].end), *g.rotation[ei], std::min(g.rotationWeight[ei], 1.0f)));
            continue;
        }
        const glm::vec3 root = P.Position(limbs[l].root), mid = P.Position(limbs[l].mid), end = P.Position(limbs[l].end);
        // The bend as animated (the middle joint away from the root-end line), steadied by a small push the way the
        // joint naturally bends: a nearly straight limb has almost no bend to read, and its direction would swing.
        const glm::vec3 axis = SafeNormalize(end - root, glm::vec3(0, -1, 0));
        glm::vec3 bend = (mid - root) - axis * glm::dot(mid - root, axis);
        const glm::vec3 natural = (l < 2 ? -forward : forward);
        // Never on the wrong side: when the animated bend passes through straight (a leg in every step) its direction
        // flips, and so would the joint. Its part towards the natural side is kept at least 5% of the limb (and its
        // sideways part as animated), which changes nothing for a clearly bent limb and keeps a straight one steady.
        const glm::vec3 nat = SafeNormalize(natural - axis * glm::dot(natural, axis), AnyPerpendicular(axis));
        const float towards = glm::dot(bend, nat);
        bend += nat * (std::max(towards, 0.05f * reach[l]) - towards);
        glm::vec3 pole = g.bendGoal[ei] ? *g.bendGoal[ei] : mid + SafeNormalize(bend, natural) * reach[l];
        TwoBone(P, limbs[l].root, limbs[l].mid, limbs[l].end, *g.position[ei], &pole, std::min(g.positionWeight[ei], 1.0f),
            g.rotation[ei], g.rotationWeight[ei], softness, false);
        // Without a rotation goal the hand / foot keeps the animation's orientation (from before the body leaned): a foot
        // on a higher step stays level however much the leg bends.
        if (!(g.rotation[ei] && g.rotationWeight[ei] > 0.0f)) {
            const glm::mat4& m = originalModel[limbs[l].end];
            const glm::quat animated = glm::normalize(glm::quat_cast(glm::mat3(SafeNormalize(glm::vec3(m[0])), SafeNormalize(glm::vec3(m[1])), SafeNormalize(glm::vec3(m[2])))));
            P.SetModelRotation(limbs[l].end, Slerp(P.Rotation(limbs[l].end), animated, std::min(g.positionWeight[ei], 1.0f)));
        }
    }
    const int head = S.Human(HumanBone::Head);
    if (g.rotation[1] && g.rotationWeight[1] > 0.0f)
        P.SetModelRotation(head, Slerp(P.Rotation(head), *g.rotation[1], std::min(g.rotationWeight[1], 1.0f)));

    if (weight < 1.0f) {
        for (size_t b = 0; b < P.local.size(); ++b) P.local[b] = Blend(original[b], P.local[b], weight);
        P.Update(0);
    }
}
}
