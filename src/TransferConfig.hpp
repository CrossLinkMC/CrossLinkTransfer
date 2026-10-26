#pragma once

#include <crosslink/CrossLink.hpp>

#include <filesystem>
#include <string>

namespace crosslink_transfer {

/// Plugin configuration, read from `plugins/CrossLinkTransfer/config/config.json`.
struct TransferConfig {
    /// Prefixes used to smuggle the verified identity to a trusted backend agent
    /// through two client-property fields the agent knows to read back.
    std::string xuidCarrierPrefix{"CrossLink-XUID:"};
    std::string deviceCarrierPrefix{"crosslink:xuid:"};

    /// Seconds a phase may take before the handoff is rolled back.
    int prewarmTimeoutSeconds{20};
    int agentTimeoutSeconds{10};
    int bindTimeoutSeconds{30};

    /// Refuse a handoff when the target server has no agent attached. Without an
    /// agent nobody can freeze or restore the player, so the transfer would only
    /// look seamless.
    bool requireTargetAgent{true};
    /// Ask the source agent to freeze the player before detaching.
    bool freezeSourcePlayer{true};
    /// Tell backends the client has no blob cache, so no chunk is ever replayed
    /// from a cache built against another server.
    bool forceDisableClientCache{true};
    /// Swallow TransferPacket: it makes the client reconnect, which is the one
    /// thing a seamless gateway must not allow.
    bool blockVanillaTransfer{true};

    [[nodiscard]] crosslink::Result<> load(std::filesystem::path const& configDir);
    [[nodiscard]] crosslink::Result<> save(std::filesystem::path const& configDir) const;
};

} // namespace crosslink_transfer
