#pragma once

#include "TransferConfig.hpp"

#include <crosslink/CrossLink.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace crosslink_transfer {

enum class HandoffPhase {
    Idle = 0,
    /// The target backend leg is being opened and logged in while the player is
    /// still fully served by the source.
    Prewarming,
    /// The target accepted the replayed login; the source agent is being asked to
    /// stop mutating this player.
    Prepared,
    /// The source agent saved and released the player.
    Detached,
    /// The target leg became the current backend and the client is being walked
    /// into the new world.
    Binding,
    /// Waiting for the client's loading screen to close.
    WaitingForLoadingScreen,
    Committing,
    Completed,
    Aborted,
    Failed,
};

[[nodiscard]] std::string_view phaseName(HandoffPhase phase) noexcept;

/// One in-flight transfer, identified by an operation id that every agent call
/// carries so retries stay idempotent.
class Handoff {
public:
    Handoff(std::string operationId, crosslink::net::PlayerSessionPtr session, crosslink::ServerId source, crosslink::ServerId target);

    [[nodiscard]] std::string const&                operationId() const noexcept { return mOperationId; }
    [[nodiscard]] crosslink::ServerId const&        source() const noexcept { return mSource; }
    [[nodiscard]] crosslink::ServerId const&        target() const noexcept { return mTarget; }
    [[nodiscard]] crosslink::net::PlayerSessionPtr  session() const { return mSession.lock(); }

    [[nodiscard]] HandoffPhase phase() const noexcept { return mPhase.load(); }
    void                       setPhase(HandoffPhase phase) noexcept { mPhase.store(phase); }
    [[nodiscard]] bool         finished() const noexcept;

    [[nodiscard]] crosslink::Result<> forwardOrQueueTargetPacket(
        crosslink::net::PlayerSession& session, crosslink::Bytes packet, bool startGame = false
    );
    [[nodiscard]] crosslink::Result<std::size_t> releaseTargetPackets(crosslink::net::PlayerSession& session);
    void clearTargetPackets();

    [[nodiscard]] crosslink::net::ConnectionPtr targetLeg() const;
    void                                        setTargetLeg(crosslink::net::ConnectionPtr leg);

    [[nodiscard]] std::chrono::steady_clock::time_point deadline() const noexcept { return mDeadline.load(); }
    void extendDeadline(std::chrono::seconds window) noexcept;
    [[nodiscard]] bool expired() const noexcept;

    void                       setFailure(std::string reason);
    [[nodiscard]] std::string  failure() const;

    // World state captured from the target's StartGame.
    std::uint64_t          targetRuntimeId{};
    std::int64_t           targetUniqueId{};
    std::int32_t           targetDimension{};
    crosslink::GameType    targetGameType{crosslink::GameType::Undefined};
    crosslink::Vec3        targetPosition{};
    /// The target's unmodified StartGame, held until the client may see the new
    /// world; its runtime id becomes the client's id when the packet is sent.
    crosslink::Bytes       startGamePacket;
    /// Set while the client is being walked through a dimension load.
    std::optional<std::uint32_t> loadingScreenId{};
    std::atomic_bool       dimensionBridgeActive{false};
    std::atomic_bool       clientLoadingStarted{false};
    std::atomic_bool       startGameDelivered{false};
    std::atomic_bool       bindingComplete{false};
    std::atomic_bool       commitStarted{false};

private:
    std::string                                  mOperationId;
    std::weak_ptr<crosslink::net::PlayerSession> mSession;
    crosslink::ServerId                          mSource;
    crosslink::ServerId                          mTarget;
    std::atomic<HandoffPhase>                    mPhase{HandoffPhase::Idle};
    mutable std::mutex                           mMutex;
    crosslink::net::ConnectionPtr                mTargetLeg;
    std::deque<std::pair<crosslink::Bytes, bool>> mTargetPackets;
    std::size_t                                  mTargetPacketBytes{};
    bool                                         mTargetPacketsReleased{};
    std::string                                  mFailure;
    std::atomic<std::chrono::steady_clock::time_point> mDeadline{std::chrono::steady_clock::now()};
};

/// Drives the transaction: prewarm, prepare, detach, bind, commit — and rolls
/// back to the source server whenever any step fails.
///
/// Phases that talk to agents run on their own worker thread, never on a packet
/// dispatch thread, so a slow backend cannot stall the player's traffic.
class HandoffCoordinator {
public:
    HandoffCoordinator(crosslink::Gateway& gateway, TransferConfig const& config);
    ~HandoffCoordinator();

    HandoffCoordinator(HandoffCoordinator const&)            = delete;
    HandoffCoordinator& operator=(HandoffCoordinator const&) = delete;

    /// Starts a transfer for the player identified by xuid or name.
    [[nodiscard]] crosslink::Result<std::shared_ptr<Handoff>> request(
        std::string_view identityKey,
        std::string_view playerName,
        crosslink::ServerId const& target
    );

    /// Called by the interceptors as the target's login sequence progresses.
    void targetReady(std::shared_ptr<Handoff> const& handoff);
    void clientLoadingStarted(std::shared_ptr<Handoff> const& handoff);
    void clientLoadingEnded(std::shared_ptr<Handoff> const& handoff);

    /// Rolls a handoff back to the source server. Idempotent.
    void abort(std::shared_ptr<Handoff> const& handoff, std::string reason);
    void cancelClosedSession(crosslink::net::PlayerSession& session);

    [[nodiscard]] std::shared_ptr<Handoff> activeFor(crosslink::net::PlayerSession& session) const;
    [[nodiscard]] std::vector<std::shared_ptr<Handoff>> active() const;

    void start();
    void stop() noexcept;

private:
    void runBindPhase(std::shared_ptr<Handoff> handoff);
    void runCommitPhase(std::shared_ptr<Handoff> handoff);
    void watchdogLoop();
    void retire(std::shared_ptr<Handoff> const& handoff);
    [[nodiscard]] crosslink::control::AgentChannelPtr agentFor(crosslink::ServerId const& server) const;
    [[nodiscard]] crosslink::control::Json callAgent(
        crosslink::control::AgentChannelPtr const& agent,
        std::string_view kind,
        crosslink::control::Json payload,
        Handoff const& handoff
    ) const;

    crosslink::Gateway&                        mGateway;
    TransferConfig const&                      mConfig;
    mutable std::recursive_mutex               mMutex;
    std::vector<std::shared_ptr<Handoff>>      mActive;
    std::atomic_bool                           mStopping{false};
    std::thread                                mWatchdog;
};

} // namespace crosslink_transfer
