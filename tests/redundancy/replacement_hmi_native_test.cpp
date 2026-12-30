#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/replacement_hmi.h"
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Replacement HMI check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
int main()
{
    const auto root = fs::temp_directory_path() / ("replacement-hmi-" + randomHex(8));
    try {
        fs::create_directories(root); chmod(root.c_str(), 0700);
        const auto operation = randomHex(16), id = replacementHmiId(operation);
        check(std::regex_match(id, std::regex("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")));
        rejected([&] { replacementHmiId("../../elsewhere"); });
        Json files{{"screens/A space.screen", "screen-data"}, {"images/Pump.svg", "image-data"}}, hashes = Json::object();
        for (auto it = files.begin(); it != files.end(); ++it) hashes[it.key()] = sha256(it.value().get<std::string>());
        Json manifest{{"files", hashes}, {"startup", "A space"}, {"revision", std::string(64, 'a')}};
        Json destination{{"files", Json::object()}, {"startup", ""}, {"revision", std::string(64, 'b')}}, staged = Json::object();
        std::set<std::string> dropped;
        bool locked = false, changed = false, prepared = false, sealed = false, installed = false, finished = false, released = false;
        int reads = 0, steps = 0;
        const auto drop = [&](const std::string &action) { if (dropped.insert(action).second) throw std::runtime_error("Simulated lost " + action + " reply"); };
        const auto source = [&](const std::string &action, const Json &body) -> Json {
            if (action == "snapshot-lock") {
                check(body.at("id") == id); locked = true; drop("snapshot");
                auto result = manifest; if (changed) result["revision"] = std::string(64, 'c'); result["ok"] = true; return result;
            }
            check(locked); ++reads;
            for (auto it = files.begin(); it != files.end(); ++it) if (action == "file?path=" + urlEncode(it.key()) + "&digest=" + hashes.at(it.key()).get<std::string>())
                return {{"data", base64Encode(it.value().get<std::string>())}, {"digest", hashes.at(it.key())}};
            throw std::runtime_error("Unexpected source action");
        };
        const auto target = [&](const std::string &action, const Json &body) -> Json {
            check(locked);
            if (action == "catalog") return destination;
            check(body.at("id") == id);
            if (action == "prepare") { check(body.at("expected") == std::string(64, 'b')); check(body.at("manifest").at("files") == hashes); prepared = true; }
            else if (action == "stage") {
                check(prepared); const auto key = body.at("path").get<std::string>();
                check(body.at("digest") == hashes.at(key) && base64Decode(body.at("data")) == files.at(key)); staged[key] = body.at("data");
            } else if (action == "seal") { check(staged.size() == files.size()); sealed = true; }
            else if (action == "install") { check(sealed); destination = manifest; installed = true; }
            else if (action == "finish") { check(installed); finished = true; }
            else if (action == "release") { check(finished); released = true; }
            else throw std::runtime_error("Unexpected target action");
            drop(action);
            return action == "install" ? Json{{"revision", manifest.at("revision")}} : Json{{"ok", true}};
        };
        Json result = Json::object();
        while (!result.value("ready", false) && steps++ < 40) {
            // Reconstruct on every call to exercise durable progress, including
            // ambiguous replies after each remote mutation already succeeded.
            ReplacementHmiRestore restore(root / "state.json", source, target);
            try { result = restore.step(operation); } catch (const std::runtime_error &) {}
        }
        check(result.value("ready", false) && result.at("copied") == 2 && result.at("total") == 2);
        check(released && locked && reads == 3 && destination == manifest);
        check(dropped.size() == 7);
        ReplacementHmiRestore restore(root / "state.json", source, target);
        rejected([&] { restore.step(randomHex(16)); });
        changed = true; rejected([&] { restore.step(operation); }); changed = false;
        destination["startup"] = "external-change"; rejected([&] { restore.step(operation); });
        destination = manifest; check(restore.step(operation).at("ready") == true);
        fs::remove_all(root); std::cout << checks << " native replacement HMI checks passed\n";
    } catch (const std::exception &error) { fs::remove_all(root); std::cerr << error.what() << '\n'; return 1; }
}
