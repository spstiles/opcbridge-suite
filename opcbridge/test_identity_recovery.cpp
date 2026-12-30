#include "identity_recovery.h"
#include <cassert>
#include <iostream>
using Json = nlohmann::json;
int main() {
    namespace fs = std::filesystem;
    char path[] = "/tmp/opcbridge-identity-recovery-XXXXXX"; assert(mkdtemp(path)); const fs::path root(path);
    try {
        assert(recoverable_identity_source("local", "", "192.0.2.1", "failed"));
        assert(recoverable_identity_source("central", "http://192.0.2.1:8080", "192.0.2.1", "failed"));
        assert(recoverable_identity_source("central", "HTTPS://FAILED:3010", "192.0.2.1", "failed"));
        assert(!recoverable_identity_source("central", "https://separate-controller:8080", "192.0.2.1", "failed"));
        auto read = [](const fs::path &file) { std::ifstream in(file); return Json::parse(in); };
        auto directory = [](const std::string &hash) { return Json{{"timeoutMinutes", 15}, {"groups", Json::array({{{"id", "admin"}, {"permissions", Json::array({"auth.manage_users"})}}})},
            {"users", Json::array({{{"username", "operator"}, {"groups", Json::array({"admin"})}, {"kdf", {{"algo", "pbkdf2-sha256"}, {"saltB64", "salt"}, {"hashB64", hash}}}}})}}; };
        const auto old = directory("old-local"), active = directory("current-cached"), updated = directory("new-password");
        const std::string id(32, 'a');
        auto reject = [](auto fn) { bool failed = false; try { fn(); } catch (const std::exception &) { failed = true; } assert(failed); };
        for (const auto &stop : {"directory", "identity"}) {
            const auto source = root / stop; fs::create_directories(source);
            IdentityRecoveryStore::atomic(source / "passwords.jsonc", old.dump());
            IdentityRecoveryStore::atomic(source / "passwords.central.jsonc", active.dump());
            IdentityRecoveryStore::atomic(source / "identity.json", Json{{"mode", "central"}, {"central_url", "failed-source"}}.dump());
            IdentityRecoveryStore crashing(source, [&](const auto &point) { if (point == stop) throw std::runtime_error("Power loss"); });
            reject([&] { crashing.install(id, active, true, "peer2", "http://survivor:8080", "survivor", active); });
            const auto settings = read(source / "identity.json");
            assert(read(source / (settings.at("mode") == "central" ? "passwords.central.jsonc" : "passwords.jsonc")) == active);
            IdentityRecoveryStore(source).install(id, active, true, "peer2", "http://survivor:8080", "survivor", active);
            assert(read(source / "identity.json").at("mode") == "local");
            assert(read(source / "passwords.jsonc") == active);
            const auto recovery = read(source / ".identity-recovery" / (id + ".json"));
            assert(Json::parse(recovery.at("before_local").get<std::string>()) == old);
            assert(Json::parse(recovery.at("before_cache").get<std::string>()) == active);
            IdentityRecoveryStore::atomic(source / "passwords.jsonc", updated.dump());
            IdentityRecoveryStore(source).install(id, updated, true, "peer2", "http://survivor:8080", "survivor", updated);
            assert(read(source / "passwords.jsonc") == updated); // Never replay the old frozen snapshot.
        }
        const auto target = root / "target"; fs::create_directories(target);
        IdentityRecoveryStore::atomic(target / "passwords.jsonc", old.dump());
        IdentityRecoveryStore replica(target);
        replica.install(id, active, false, "peer2", "http://survivor:8080", "survivor", old);
        replica.install(id, updated, false, "peer2", "http://survivor:8080", "survivor", active);
        assert(read(target / "passwords.jsonc") == old && read(target / "passwords.central.jsonc") == updated);
        assert(read(target / "identity.json").at("transport") == "redundancy");
        fs::remove(target / "passwords.central.jsonc");
        replica.install(id, updated, false, "peer2", "http://survivor:8080", "survivor", updated);
        assert(read(target / "passwords.central.jsonc") == updated);
        assert((fs::status(target / "passwords.central.jsonc").permissions() & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
        reject([&] { replica.install(id, Json::object(), false, "peer2", "", "", updated); });
        reject([&] { replica.install("../escape", active, false, "peer2", "", "", updated); });
        fs::remove_all(root); std::cout << "Identity recovery persistence checks passed\n";
    } catch (...) { fs::remove_all(root); throw; }
}
