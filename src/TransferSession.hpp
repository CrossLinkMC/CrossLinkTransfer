#pragma once

#include "Handoff.hpp"

#include <crosslink/CrossLink.hpp>

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>

namespace crosslink_transfer {

enum class LoadingScreenResult { Forward, Ignored, Started, Ended };

/// Everything this plugin remembers about one player session.
///
/// Runtime identities follow each delivered StartGame; login material is cached across handoffs.
class TransferSession {
public:
    explicit TransferSession(crosslink::net::PlayerSessionPtr session);

    [[nodiscard]] crosslink::net::PlayerSessionPtr session() const { return mSession.lock(); }

    // ---- cached client material ---------------------------------------
    void cacheLogin(crosslink::Bytes bytes);
    [[nodiscard]] crosslink::Bytes login() const;
    void cacheNetworkSettingsRequest(crosslink::Bytes bytes);
    [[nodiscard]] crosslink::Bytes networkSettingsRequest() const;
    void cacheClientInit(crosslink::proto::PacketId id, crosslink::Bytes bytes);
    [[nodiscard]] std::map<crosslink::proto::PacketId, crosslink::Bytes> clientInitPackets() const;

    /// True once the client finished its first login, i.e. there is material to
    /// replay. A handoff before that point is refused.
    [[nodiscard]] bool replayable() const;

    // ---- runtime id / world mapping ------------------------------------
    void setRuntimeIds(std::uint64_t clientRuntimeId, std::uint64_t backendRuntimeId);
    [[nodiscard]] std::pair<std::uint64_t, std::uint64_t> runtimeIds() const;
    [[nodiscard]] std::uint64_t clientRuntimeId() const;
    [[nodiscard]] std::uint64_t initialClientRuntimeId() const;

    void setClientDimension(std::int32_t dimension);
    [[nodiscard]] std::int32_t clientDimension() const;
    void setClientGameType(crosslink::GameType gameType);
    [[nodiscard]] crosslink::GameType clientGameType() const;
    [[nodiscard]] crosslink::Result<> synchronizeGameType(crosslink::GameType gameType);
    void setClientInputTick(std::uint64_t tick);

    [[nodiscard]] crosslink::Result<std::size_t> clearWorldEntities();
    void setClientUniqueId(std::int64_t uniqueId);
    [[nodiscard]] crosslink::Result<> deliverWorldPacket(
        crosslink::Bytes packet, bool startGame = false, crosslink::ServerId source = {}
    );
    void beginDimensionLoad(std::int32_t dimension, std::optional<std::uint32_t> loadingScreenId, bool gatewayInitiated = false);
    void resetDimensionLoad();
    [[nodiscard]] crosslink::Result<LoadingScreenResult> handleLoadingScreen(crosslink::proto::LoadingScreenPacket& packet);
    [[nodiscard]] bool dimensionLoadActive() const;
    [[nodiscard]] bool gatewayDimensionLoadActive() const;
    bool consumeGatewayDimensionAck();

    // ---- handoff --------------------------------------------------------
    [[nodiscard]] bool handoffActive() const;
    [[nodiscard]] std::shared_ptr<Handoff> handoff() const;
    void setHandoff(std::shared_ptr<Handoff> handoff);
    void clearHandoff();

private:
    std::weak_ptr<crosslink::net::PlayerSession>        mSession;
    mutable std::recursive_mutex                        mMutex;
    crosslink::Bytes                                    mLogin;
    crosslink::Bytes                                    mNetworkSettingsRequest;
    std::map<crosslink::proto::PacketId, crosslink::Bytes> mClientInit;
    std::uint64_t                                       mClientRuntimeId{};
    std::uint64_t                                       mInitialClientRuntimeId{};
    std::uint64_t                                       mBackendRuntimeId{};
    std::int32_t                                        mClientDimension{};
    crosslink::GameType                                 mClientGameType{crosslink::GameType::Undefined};
    crosslink::GameType                                 mPlayerGameType{crosslink::GameType::Undefined};
    crosslink::GameType                                 mLevelGameType{crosslink::GameType::Undefined};
    bool                                               mDimensionLoadActive{};
    bool                                               mGatewayDimensionLoad{};
    bool                                               mGatewayDimensionAckPending{};
    bool                                               mLoadingScreenStarted{};
    std::optional<std::uint32_t>                       mLoadingScreenId;
    std::optional<std::uint32_t>                       mLastGatewayLoadingScreenId;
    std::deque<crosslink::Bytes>                       mBeforeLoadingStart;
    std::deque<crosslink::Bytes>                       mDeferredActors;
    std::size_t                                        mDimensionQueuedBytes{};
    std::size_t                                        mActorSpawnsLogged{};
    std::int64_t                                       mClientUniqueId{};
    std::uint64_t                                      mClientInputTick{};
    std::set<std::int64_t>                             mVisibleActors;
    std::shared_ptr<Handoff>                            mHandoff;
};

/// Key used in `PlayerSession::setState`, so the state dies with the session.
inline constexpr std::string_view sessionStateKey = "crosslink-transfer";

/// Fetches (and on first use creates) the transfer state of a session.
[[nodiscard]] std::shared_ptr<TransferSession> transferSession(crosslink::net::PlayerSession& session);

} // namespace crosslink_transfer
