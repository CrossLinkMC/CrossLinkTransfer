#pragma once

#include "Handoff.hpp"

#include <crosslink/CrossLink.hpp>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace crosslink_transfer {

/// Everything this plugin remembers about one player session.
///
/// It outlives any single handoff: the client keeps the runtime id it was first
/// shown, while every backend assigns its own, so the mapping has to stay for as
/// long as the session does. The cached login material is what makes replaying a
/// login on a second backend possible at all.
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
    void setClientRuntimeId(std::uint64_t runtimeId);
    [[nodiscard]] std::uint64_t clientRuntimeId() const;
    void setBackendRuntimeId(std::uint64_t runtimeId);
    [[nodiscard]] std::uint64_t backendRuntimeId() const;

    void setClientDimension(std::int32_t dimension);
    [[nodiscard]] std::int32_t clientDimension() const;
    void setClientGameType(crosslink::GameType gameType);
    [[nodiscard]] crosslink::GameType clientGameType() const;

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
    std::uint64_t                                       mBackendRuntimeId{};
    std::int32_t                                        mClientDimension{};
    crosslink::GameType                                 mClientGameType{crosslink::GameType::Undefined};
    std::shared_ptr<Handoff>                            mHandoff;
};

/// Key used in `PlayerSession::setState`, so the state dies with the session.
inline constexpr std::string_view sessionStateKey = "crosslink-transfer";

/// Fetches (and on first use creates) the transfer state of a session.
[[nodiscard]] std::shared_ptr<TransferSession> transferSession(crosslink::net::PlayerSession& session);

} // namespace crosslink_transfer
