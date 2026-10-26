#include "TransferConfig.hpp"

#include <nlohmann/json.hpp>

#include <format>
#include <fstream>
#include <sstream>

namespace crosslink_transfer {
namespace {

using Json = nlohmann::ordered_json;

template <typename T>
void read(Json const& json, std::string_view key, T& target) {
    const auto found = json.find(key);
    if (found == json.end() || found->is_null()) return;
    if constexpr (std::is_same_v<T, std::string>) {
        if (found->is_string()) target = found->get<std::string>();
    } else if constexpr (std::is_same_v<T, bool>) {
        if (found->is_boolean()) target = found->get<bool>();
    } else {
        if (found->is_number_integer()) target = static_cast<T>(found->get<long long>());
    }
}

} // namespace

crosslink::Result<> TransferConfig::load(std::filesystem::path const& configDir) {
    const auto path = configDir / "config.json";
    std::error_code ignored;
    if (!std::filesystem::exists(path, ignored)) return save(configDir);

    std::ifstream input{path};
    if (!input) return std::unexpected(crosslink::Error{std::format("cannot open '{}'", path.string())});
    std::stringstream buffer;
    buffer << input.rdbuf();

    const auto json = Json::parse(buffer.str(), nullptr, false, true);
    if (json.is_discarded()) return std::unexpected(crosslink::Error{std::format("'{}' is not valid JSON", path.string())});

    read(json, "xuidCarrierPrefix", xuidCarrierPrefix);
    read(json, "deviceCarrierPrefix", deviceCarrierPrefix);
    read(json, "prewarmTimeoutSeconds", prewarmTimeoutSeconds);
    read(json, "agentTimeoutSeconds", agentTimeoutSeconds);
    read(json, "bindTimeoutSeconds", bindTimeoutSeconds);
    read(json, "requireTargetAgent", requireTargetAgent);
    read(json, "freezeSourcePlayer", freezeSourcePlayer);
    read(json, "forceDisableClientCache", forceDisableClientCache);
    read(json, "blockVanillaTransfer", blockVanillaTransfer);
    return {};
}

crosslink::Result<> TransferConfig::save(std::filesystem::path const& configDir) const {
    std::error_code ignored;
    std::filesystem::create_directories(configDir, ignored);

    auto json = Json::object();
    json["xuidCarrierPrefix"] = xuidCarrierPrefix;
    json["deviceCarrierPrefix"] = deviceCarrierPrefix;
    json["prewarmTimeoutSeconds"] = prewarmTimeoutSeconds;
    json["agentTimeoutSeconds"] = agentTimeoutSeconds;
    json["bindTimeoutSeconds"] = bindTimeoutSeconds;
    json["requireTargetAgent"] = requireTargetAgent;
    json["freezeSourcePlayer"] = freezeSourcePlayer;
    json["forceDisableClientCache"] = forceDisableClientCache;
    json["blockVanillaTransfer"] = blockVanillaTransfer;

    const auto path = configDir / "config.json";
    std::ofstream output{path};
    if (!output) return std::unexpected(crosslink::Error{std::format("cannot write '{}'", path.string())});
    output << json.dump(4) << '\n';
    return {};
}

} // namespace crosslink_transfer
