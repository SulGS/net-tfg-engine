#pragma once
#include "ecs/ecs.hpp"
#include "netcode/netcode_common.hpp"
#include <vector>
#include <string>

class IDeltaHandler {
public:
    virtual ~IDeltaHandler() = default;

    virtual void Apply(const DeltaStateBlob& delta, GameStateBlob& currentState) = 0;

    virtual void Check(const GameStateBlob& prevState,
        const GameStateBlob& currentState,
        std::vector<DeltaStateBlob>& outDeltas) = 0;

    virtual bool Compare(const DeltaStateBlob& delta,
        const GameStateBlob& currentState) = 0;

    // Client only, after Compare found a difference: does it matter enough to re-simulate the predicted frames? The
    // deltas are applied to the confirmed snapshot either way; this only decides whether the frames predicted after it
    // are re-run. Default: any difference does. A handler can tolerate float noise, or fields that local prediction
    // never reads (other players' ships are drawn at server time and don't feed the local simulation).
    virtual bool NeedsResimulation(const DeltaStateBlob& delta, const GameStateBlob& predictedState, int localPlayerId)
    {
        (void)localPlayerId;
        return !Compare(delta, predictedState);
    }

    // Human-readable first difference found by Compare, for the reconciliation log ("" = not implemented).
    virtual std::string DescribeMismatch(const DeltaStateBlob& delta, const GameStateBlob& currentState) const { return ""; }
};