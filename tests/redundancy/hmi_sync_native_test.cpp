#include "../../redundancy/hmi_sync.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool value) { ++checks; if (!value) throw std::runtime_error("HMI sync check failed: " + std::to_string(checks)); }
int main() {
    try {
        check(hmiSyncDecision(true, "old", "old", "new") == "copy");
        check(hmiSyncDecision(true, "old", "local", "new") == "conflict");
        check(hmiSyncDecision(false, nullptr, nullptr, "new") == "copy");
        check(hmiSyncDecision(false, nullptr, "local", nullptr) == "conflict");
        check(hmiSyncDecision(true, nullptr, "local", nullptr) == "conflict");
        check(hmiSyncDecision(true, nullptr, nullptr, "new") == "copy");
        check(hmiSyncDecision(true, "old", nullptr, "old") == "conflict");
        check(hmiSyncDecision(true, "old", "old", nullptr) == "copy");
        check(hmiSyncDecision(true, "old", nullptr, nullptr) == "match");
        check(hmiSyncDecision(false, nullptr, nullptr, nullptr) == "match");
        check(hmiSyncDecision(false, "", "", "Main", true) == "copy");
        check(hmiSyncDecision(false, "", "Local", "Main", true) == "conflict");
        check(hmiSyncDecision(true, "Main", "Main", "", true) == "copy");
        const Json files{{"screens/Folder/Main.screen", "a"}, {"images/pump.svg", "b"}};
        check(hmiStartupAvailable(files, files, "Folder/Main"));
        check(hmiStartupAvailable(files, files, "Folder/Main.screen"));
        check(hmiStartupAvailable(files, files, ""));
        check(!hmiStartupAvailable(Json::object(), files, "Folder/Main"));
        check(!hmiStartupAvailable({{"screens/Folder/Main.screen", "local"}}, files, "Folder/Main"));
        const Json catalog{{"files", files}, {"startup", "Folder/Main"}, {"sync_base", {{"files", {{"screens/Folder/Main.screen", "a"}, {"images/pump.svg", "b"}, {"images/deleted.svg", nullptr}}}, {"startup_known", true}, {"startup", "Folder/Main"}}}};
        check(hmiHistoryMatches(catalog));
        auto stale = catalog; stale["sync_base"]["files"]["images/deleted.svg"] = "old";
        check(!hmiHistoryMatches(stale));
        stale = catalog; stale["sync_base"]["startup_known"] = false; check(!hmiHistoryMatches(stale));
        check(hmiSyncPaths(files, Json::object(), catalog.at("sync_base").at("files")).count("images/deleted.svg") == 1);
        std::cout << checks << " native HMI synchronization checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
