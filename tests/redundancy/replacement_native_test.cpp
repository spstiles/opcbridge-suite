#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "../../redundancy/replacement_coordinator.h"
#include <iostream>

using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Replacement check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main()
{
    fs::path temporary;
    try {
        std::string pattern = (fs::temp_directory_path() / "opcbridge-replacement-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not create test directory");
        temporary = buffer.data();
        initializeNativeCluster(temporary / "cluster", {"192.0.2.1", "192.0.2.2", "192.0.2.3"});
        for (const std::string member : {"peer1", "peer2"}) {
            const std::string other = member == "peer1" ? "peer2" : "peer1";
            const auto root = temporary / member;
            createPrivateDirectory(root / "enrollment");
            fs::copy(temporary / "cluster" / member, root / "peer", fs::copy_options::recursive);
            writeJson(root / "enrollment/activation.json", {{"phase", "enabled"}, {"shared_address", "192.0.2.50"}});
            writeJson(root / "member-names.json", {{"peer1", "first-host"}, {"peer2", "second-host"}, {"witness", "witness-host"}});
            RecoveryAuthority(root).install(RecoveryAuthority::fromInitialCluster(temporary / "cluster"), readText(root / "peer/ca.crt"));
            EnrollmentDependencies enrollmentDependencies; enrollmentDependencies.quorum = [](const auto &) { return true; };
            enrollmentDependencies.startServices = [](const auto &) { throw std::runtime_error("Preparation must never start services"); };
            EnrollmentService enrollment(root, "peer", getgid(), enrollmentDependencies);
            const auto roleFile = root / "role.json";
            std::int64_t now = 1000000, revision = 7, journalRevision = 20;
            Json records{{activeRoleKey, {{"value", base64Encode(member)}, {"mod_revision", revision}}}};
            records[replacementWitnessCapabilityKey] = {{"value", base64Encode(base64Encode(Json{{"protocol", 2}, {"cluster_identity", sha256(readText(root / "peer/ca.crt"))}}.dump()))}, {"lease", 99}, {"mod_revision", 2}};
            const auto updateRole = [&] { writeJson(roleFile, {{"member", member}, {"quorum_ok", true}, {"active_node", member}, {"detail", "Active"}, {"updated_ms", now}, {"shared_address", "192.0.2.50"}}); };
            updateRole();
            bool witnessOnline = true, oldOnline = false, enrolled = false, loseRace = false;
            std::string targetHostname = "replacement-host", workspaceRevision(64, 'a');
            Json accountSource{{"mode", "local"}, {"url", ""}};
            int transactions = 0, requests = 0;
            ReplacementDependencies dependencies;
            dependencies.roleStatus = roleFile; dependencies.now = [&] { return now; };
            dependencies.available = [&](const auto &, const auto &, const auto &name) { return name == "witness" ? witnessOnline : oldOnline; };
            dependencies.identity = [&](const auto &, const auto &code) {
                if (code != std::string(64, 'c') + "." + std::string(32, 'd')) throw std::runtime_error("The pairing code is incorrect.");
                return Json{{"instance", "peer"}, {"enrolled", enrolled}, {"hostname", targetHostname}, {"replacement_protocol", 3},
                    {"interfaces", Json::array({{{"addr_info", Json::array({{{"local", "192.0.2.4"}, {"prefixlen", 24}}, {{"local", member == "peer1" ? "192.0.2.2" : "192.0.2.1"}, {"prefixlen", 24}}})}}})}};
            };
            dependencies.sourceSnapshot = [&] { return Json{{"workspace", workspaceRevision}, {"hmi", std::string(64, 'b')}, {"account_source", accountSource}}; };
            Json membership = Json::array();
            for (const auto &name : {"peer1", "peer2", "witness"}) membership.push_back({{"ID", membership.size() + 1}, {"name", name},
                {"peerURLs", Json::array({"https://" + members(readJson(root / "peer/etcd.json")).at(name).get<std::string>() + ":2380"})}});
            // Parse the real wire representation, including the unsigned range
            // above INT64_MAX that small sequential fixture IDs cannot cover.
            for (std::size_t index = 0; index < membership.size(); ++index)
                membership[index]["ID"] = Json::parse(index == 0 ? "18446744073709551613" : index == 1 ? "18446744073709551614" : "18446744073709551615");
            const auto request = [&](const auto &arguments, const auto &) {
                ++requests; check(arguments == std::vector<std::string>{"member", "list"}); return Json{{"members", membership}};
            };
            const auto transaction = [&](const auto &compares, const auto &writes) {
                ++transactions;
                check(compares.size() == 6);
                check(compares.front() == "mod(\"" + std::string(activeRoleKey) + "\") = \"" + std::to_string(revision) + "\"");
                if (loseRace) return false;
                check(writes.size() == 1 && writes.front().rfind("put " + std::string(replacementKey) + " ", 0) == 0);
                const auto value = writes.front().substr(std::string("put ").size() + std::string(replacementKey).size() + 1);
                records[replacementKey] = {{"value", base64Encode(value)}, {"mod_revision", ++journalRevision}};
                return true;
            };
            ReplacementCoordinator coordinator(root, temporary / "run", enrollment, dependencies, [&] { return records; }, transaction, request);
            Json input{{"replacement_address", "192.0.2.4"}, {"pairing_code", std::string(64, 'c') + "." + std::string(32, 'd')}};
            check(coordinator.status().at("replacement").is_null());
            const auto originalConfig = readText(root / "peer/etcd.json");
            const auto preview = coordinator.preview(input).at("replacement");
            check(preview.at("source_member") == member && preview.at("failed_member") == other);
            check(preview.at("replacement_hostname") == "replacement-host");
            check(transactions == 0 && !records.contains(replacementKey));
            check(preview.dump().find("pairing_code") == std::string::npos && preview.dump().find(input.at("pairing_code").get<std::string>()) == std::string::npos);
            const auto privateFile = root / "enrollment/replacement" / (preview.at("operation_id").get<std::string>() + ".json");
            struct stat mode{};
            check(stat(privateFile.c_str(), &mode) == 0 && (mode.st_mode & 0777) == 0600);
            check(stat((root / "enrollment/replacement").c_str(), &mode) == 0 && (mode.st_mode & 0777) == 0700);
            const Json operation{{"operation_id", preview.at("operation_id")}};
            const auto secondPreview = coordinator.preview(input).at("replacement");
            check(secondPreview.at("operation_id") != preview.at("operation_id"));
            check(fs::exists(privateFile));

            workspaceRevision = std::string(64, 'e'); rejected([&] { coordinator.prepare(operation); }); workspaceRevision = std::string(64, 'a');
            targetHostname = "changed-host"; rejected([&] { coordinator.prepare(operation); }); targetHostname = "replacement-host";
            oldOnline = true; rejected([&] { coordinator.prepare(operation); }); oldOnline = false;
            witnessOnline = false; rejected([&] { coordinator.prepare(operation); }); witnessOnline = true;
            enrolled = true; rejected([&] { coordinator.prepare(operation); }); enrolled = false;
            now += 300001; updateRole(); rejected([&] { coordinator.prepare(operation); }); now -= 300001; updateRole();
            loseRace = true; rejected([&] { coordinator.prepare(operation); }); loseRace = false;
            check(!records.contains(replacementKey));
            const auto prepared = coordinator.prepare(operation).at("replacement");
            check(prepared.at("phase") == "prepared" && replacementPending(records));
            const Json workspaceIntent{{"operation_id", "12345678-1234-1234-1234-123456789abc"}, {"authority_revision", revision},
                {"expected_revisions", {{"peer1", std::string(64, 'a')}, {"peer2", std::string(64, 'a')}}}, {"candidate_revision", std::string(64, 'b')}};
            bool workspaceBlocked = false;
            try { recordWorkspacePlan(workspaceIntent, member, activeRoleKey, records, transaction); }
            catch (const std::exception &error) { workspaceBlocked = std::string(error.what()).find("replacement") != std::string::npos; }
            check(workspaceBlocked);

            const auto count = transactions;
            check(coordinator.prepare(operation).at("replacement") == prepared && transactions == count);
            // Recreate the process to prove status and cancellation do not depend on in-memory state.
            ReplacementCoordinator restarted(root, temporary / "run", enrollment, dependencies, [&] { return records; }, transaction, request);
            check(restarted.status().at("replacement") == prepared);
            check(restarted.status().dump().find(input.at("pairing_code").get<std::string>()) == std::string::npos);
            rejected([&] { restarted.preview(input); });
            rejected([&] { restarted.cancel({{"operation_id", std::string(32, '0')}}); });
            // A restart can establish a new role revision; an uncommitted reservation remains cancellable.
            records[activeRoleKey]["mod_revision"] = ++revision; updateRole();
            // Simulate a filesystem cleanup failure after the durable cancellation decision.
            fs::remove(privateFile); fs::create_directory(privateFile); writeAtomic(privateFile / "blocked", "test");
            rejected([&] { restarted.cancel(operation); });
            check(restarted.status().at("replacement").at("phase") == "cancelled");
            fs::remove_all(privateFile); writeJson(privateFile, {{"cleanup_retry", true}});
            check(restarted.cancel(operation).at("replacement").at("phase") == "cancelled");
            check(!replacementPending(records) && !fs::exists(privateFile));
            const auto cancelledTransactions = transactions;
            check(restarted.cancel(operation).at("replacement").at("phase") == "cancelled" && transactions == cancelledTransactions);
            check(readText(root / "peer/etcd.json") == originalConfig);
            // Same-address replacements use the failed server's address, never this server or the VIP.
            auto same = input; same["replacement_address"] = members(readJson(root / "peer/etcd.json")).at(other);
            check(coordinator.preview(same).at("replacement").at("replacement_address") == same.at("replacement_address"));
            for (const auto &address : {"192.0.2.50", "192.0.2.3", "127.0.0.1", "224.0.0.1"}) {
                auto invalid = input; invalid["replacement_address"] = address; rejected([&] { coordinator.preview(invalid); });
            }
            auto invalid = input; invalid["failed_member"] = member; rejected([&] { coordinator.preview(invalid); });
            invalid = input; invalid["pairing_code"] = "wrong"; rejected([&] { coordinator.preview(invalid); });
            membership[0]["isLearner"] = true; rejected([&] { coordinator.preview(input); }); membership[0].erase("isLearner");
            writeJson(roleFile, {{"member", member}, {"quorum_ok", true}, {"active_node", member}, {"detail", "Active"}, {"updated_ms", now - 13000}, {"shared_address", "192.0.2.50"}});
            rejected([&] { coordinator.preview(input); }); updateRole();
            records[activeRoleKey]["value"] = base64Encode(other); rejected([&] { coordinator.preview(input); }); records[activeRoleKey]["value"] = base64Encode(member);
            records[handoffKey] = {{"value", "not-used"}, {"mod_revision", 100}}; rejected([&] { coordinator.preview(input); }); records.erase(handoffKey);
            const auto originalId = membership[0].at("ID");
            for (const auto &invalid : {Json(0), Json(-1), Json(true), Json(1.5), Json(nullptr), Json("123"), membership[1].at("ID")}) {
                membership[0]["ID"] = invalid; rejected([&] { coordinator.preview(input); });
            }
            for (const auto &valid : {Json(1), Json::parse("9223372036854775807"), Json::parse("9223372036854775808"), originalId}) {
                membership[0]["ID"] = valid; check(coordinator.preview(input).at("replacement").at("quorum_members").size() == 3);
            }
            membership[0]["ID"] = originalId;
            accountSource = {{"mode", "central"}, {"url", "http://external-directory:8080"}};
            rejected([&] { coordinator.preview(input); });
            accountSource = {{"mode", "central"}, {"url", "http://" + members(readJson(root / "peer/etcd.json")).at(other).get<std::string>() + ":8080"}};
            check(coordinator.preview(input).at("replacement").at("source_revisions").at("account_source") == accountSource);
            check(requests > 0 && readText(root / "peer/etcd.json") == originalConfig);
        }
        fs::remove_all(temporary);
        std::cout << checks << " native replacement checks passed\n";
    } catch (const std::exception &error) { if (!temporary.empty()) fs::remove_all(temporary); std::cerr << error.what() << '\n'; return 1; }
}
