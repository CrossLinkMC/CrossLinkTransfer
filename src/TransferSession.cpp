#include "TransferSession.hpp"

namespace crosslink_transfer {

TransferSession::TransferSession(crosslink::net::PlayerSessionPtr session) : mSession(std::move(session)) {}

void TransferSession::cacheLogin(crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mLogin = std::move(bytes);
}

crosslink::Bytes TransferSession::login() const {
    std::lock_guard lock{mMutex};
    return mLogin;
}

void TransferSession::cacheNetworkSettingsRequest(crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mNetworkSettingsRequest = std::move(bytes);
}

crosslink::Bytes TransferSession::networkSettingsRequest() const {
    std::lock_guard lock{mMutex};
    return mNetworkSettingsRequest;
}

void TransferSession::cacheClientInit(crosslink::proto::PacketId id, crosslink::Bytes bytes) {
    std::lock_guard lock{mMutex};
    mClientInit.insert_or_assign(id, std::move(bytes));
}

std::map<crosslink::proto::PacketId, crosslink::Bytes> TransferSession::clientInitPackets() const {
    std::lock_guard lock{mMutex};
    return mClientInit;
}

bool TransferSession::replayable() const {
    std::lock_guard lock{mMutex};
    return !mLogin.empty() && !mNetworkSettingsRequest.empty();
}

void TransferSession::setClientRuntimeId(std::uint64_t runtimeId) {
    std::lock_guard lock{mMutex};
    mClientRuntimeId = runtimeId;
}

std::uint64_t TransferSession::clientRuntimeId() const {
    std::lock_guard lock{mMutex};
    return mClientRuntimeId;
}

void TransferSession::setBackendRuntimeId(std::uint64_t runtimeId) {
    std::lock_guard lock{mMutex};
    mBackendRuntimeId = runtimeId;
}

std::uint64_t TransferSession::backendRuntimeId() const {
    std::lock_guard lock{mMutex};
    return mBackendRuntimeId;
}

void TransferSession::setClientDimension(std::int32_t dimension) {
    std::lock_guard lock{mMutex};
    mClientDimension = dimension;
}

std::int32_t TransferSession::clientDimension() const {
    std::lock_guard lock{mMutex};
    return mClientDimension;
}

void TransferSession::setClientGameType(crosslink::GameType gameType) {
    std::lock_guard lock{mMutex};
    mClientGameType = gameType;
}

crosslink::GameType TransferSession::clientGameType() const {
    std::lock_guard lock{mMutex};
    return mClientGameType;
}

bool TransferSession::handoffActive() const {
    std::lock_guard lock{mMutex};
    return mHandoff != nullptr && !mHandoff->finished();
}

std::shared_ptr<Handoff> TransferSession::handoff() const {
    std::lock_guard lock{mMutex};
    return mHandoff;
}

void TransferSession::setHandoff(std::shared_ptr<Handoff> handoff) {
    std::lock_guard lock{mMutex};
    mHandoff = std::move(handoff);
}

void TransferSession::clearHandoff() {
    std::lock_guard lock{mMutex};
    mHandoff.reset();
}

std::shared_ptr<TransferSession> transferSession(crosslink::net::PlayerSession& session) {
    auto existing = session.typedState<TransferSession>(sessionStateKey);
    if (existing) return existing;
    // The session is always held by a shared_ptr in the registry, so this cannot
    // be called from a stack-allocated session.
    auto created = std::make_shared<TransferSession>(session.shared_from_this());
    session.setState(sessionStateKey, created);
    return created;
}

} // namespace crosslink_transfer
