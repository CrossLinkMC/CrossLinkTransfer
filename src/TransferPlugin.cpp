#include "TransferPlugin.hpp"

#include "ControlProtocol.hpp"
#include "TransferSession.hpp"

#include <format>

namespace crosslink_transfer {

TransferPlugin& TransferPlugin::getInstance() {
    static TransferPlugin instance;
    return instance;
}

bool TransferPlugin::load() {
    auto& self = getSelf();
    if (auto loaded = mConfig.load(self.configDir()); !loaded) {
        self.logger().warn("using default configuration: {}", loaded.error().message);
    }
    mCoordinator = std::make_unique<HandoffCoordinator>(self.gateway(), mConfig);
    mLoginCapture = std::make_shared<LoginCaptureInterceptor>(mConfig);
    mRuntimeId = std::make_shared<RuntimeIdInterceptor>();
    mHandoffDriver = std::make_shared<HandoffInterceptor>(*mCoordinator, mConfig);

    self.logger().info(
        "CrossLinkTransfer {} loaded (prewarm {}s, bind {}s, target agent required: {})",
        self.manifest().versionString(),
        mConfig.prewarmTimeoutSeconds,
        mConfig.bindTimeoutSeconds,
        mConfig.requireTargetAgent ? "yes" : "no"
    );
    return true;
}

bool TransferPlugin::enable() {
    auto& self = getSelf();
    auto plugin = std::static_pointer_cast<crosslink::plugin::Plugin>(crosslink::plugin::NativePlugin::current());

    // Interceptors are installed per session as soon as a player connects.
    self.gateway().events().on<crosslink::SessionOpenedEvent>(
        [this](crosslink::SessionOpenedEvent& event) { onSessionOpened(event); },
        0,
        plugin
    );
    // The gateway re-signs every login; this is where the verified identity is
    // attached for a trusted backend agent, and where the original login is cached
    // for a later replay.
    self.gateway().events().on<crosslink::LoginOutboundEvent>(
        [this](crosslink::LoginOutboundEvent& event) { onLoginOutbound(event); },
        0,
        plugin
    );

    self.gateway().agents().subscribe(
        protocol::transferRequest,
        [this](crosslink::control::AgentChannel& agent, crosslink::control::Json const& payload) {
            onTransferRequest(agent, payload);
            return crosslink::control::Json::object();
        },
        0,
        plugin
    );

    self.gateway().events().on<crosslink::SessionClosedEvent>(
        [this](crosslink::SessionClosedEvent& event) {
            if (event.session) mCoordinator->cancelClosedSession(*event.session);
        },
        0,
        plugin
    );

    mCoordinator->start();
    self.logger().info("enabled");
    return true;
}

bool TransferPlugin::disable() {
    auto& self = getSelf();
    if (mCoordinator) {
        for (auto const& handoff : mCoordinator->active()) {
            mCoordinator->abort(handoff, "the transfer plugin is shutting down");
        }
        mCoordinator->stop();
    }
    self.gateway().agents().unsubscribeAll(crosslink::plugin::NativePlugin::current());
    self.gateway().events().cancelAll(crosslink::plugin::NativePlugin::current());
    for (auto const& session : self.gateway().sessions().all()) session->pipeline().removeAll(crosslink::plugin::NativePlugin::current());
    self.logger().info("disabled");
    return true;
}

bool TransferPlugin::unload() {
    mCoordinator.reset();
    mLoginCapture.reset();
    mRuntimeId.reset();
    mHandoffDriver.reset();
    return true;
}

void TransferPlugin::onSessionOpened(crosslink::SessionOpenedEvent& event) {
    if (!event.session) return;
    auto plugin = std::static_pointer_cast<crosslink::plugin::Plugin>(crosslink::plugin::NativePlugin::current());
    auto& pipeline = event.session->pipeline();

    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::PlayerAuthInput, 0, mLoginCapture, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::RequestNetworkSettings, 0, mLoginCapture, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::ClientCacheStatus, 0, mLoginCapture, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::RequestChunkRadius, 0, mLoginCapture, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::UpdateClientOptions, 0, mLoginCapture, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, crosslink::proto::PacketId::ServerboundPackSettingChange, 0, mLoginCapture, plugin);

    // Wildcard interceptors: runtime ids have to be translated for every packet
    // that carries one, and the handoff driver has to see the target's whole login
    // sequence.
    pipeline.add(crosslink::net::Flow::ToClient, std::nullopt, 100, mRuntimeId, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, std::nullopt, 100, mRuntimeId, plugin);
    pipeline.add(crosslink::net::Flow::ToClient, std::nullopt, 200, mHandoffDriver, plugin);
    pipeline.add(crosslink::net::Flow::ToBackend, std::nullopt, 200, mHandoffDriver, plugin);
}

void TransferPlugin::onLoginOutbound(crosslink::LoginOutboundEvent& event) {
    if (!event.session) return;
    auto state = transferSession(*event.session);

    // Cache the login as the client sent it, before the gateway re-signs it, so a
    // second backend can be logged in with the same material.
    state->cacheLogin(event.login.bytes());

    if (const auto& identity = event.session->identity(); !identity.xuid.empty()) {
        event.deviceIdOverride = mConfig.deviceCarrierPrefix + identity.xuid;
        event.deviceModelOverride = mConfig.xuidCarrierPrefix + identity.xuid;
    }
}

void TransferPlugin::onTransferRequest(crosslink::control::AgentChannel& agent, crosslink::control::Json const& payload) {
    const auto identity = payload.value(std::string{protocol::fields::identity}, std::string{});
    const auto xuid = payload.value(std::string{protocol::fields::xuid}, std::string{});
    const auto name = payload.value(std::string{protocol::fields::playerName}, std::string{});
    const auto target = payload.value(std::string{protocol::fields::target}, std::string{});

    const auto key = !identity.empty() ? identity : (!xuid.empty() ? xuid : name);
    auto& self = getSelf();

    const auto handoff = mCoordinator->request(key, name, crosslink::ServerId{target});
    if (!handoff) {
        self.logger().warn(
            "transfer request from agent '{}' for '{}' -> '{}' refused: {}",
            agent.server().str(),
            key,
            target,
            handoff.error().message
        );
        auto reply = crosslink::control::Json::object();
        reply[std::string{protocol::fields::accepted}] = false;
        reply[std::string{protocol::fields::reason}] = handoff.error().message;
        (void)agent.notify(std::string{protocol::transferRequest} + ".rejected", reply);
        return;
    }

    self.logger().info("transfer request from agent '{}' accepted as {}", agent.server().str(), (*handoff)->operationId());
    auto reply = crosslink::control::Json::object();
    reply[std::string{protocol::fields::accepted}] = true;
    reply[std::string{protocol::fields::operationId}] = (*handoff)->operationId();
    reply[std::string{protocol::fields::phase}] = std::string{phaseName((*handoff)->phase())};
    (void)agent.notify(std::string{protocol::transferRequest} + ".accepted", reply);
}

} // namespace crosslink_transfer

CL_REGISTER_PLUGIN(crosslink_transfer::TransferPlugin, crosslink_transfer::TransferPlugin::getInstance())
