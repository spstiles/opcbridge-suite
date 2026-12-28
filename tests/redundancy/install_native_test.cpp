#include "../../redundancy/native_common.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Native installer check failed: " + std::to_string(checks)); }
void replaceAll(std::string &text, const std::string &from, const std::string &to)
{ for (std::size_t position = 0; (position = text.find(from, position)) != std::string::npos; position += to.size()) text.replace(position, from.size(), to); }

int main(int argc, char **argv)
{
    fs::path temporary;
    try {
        if (argc != 2) throw std::runtime_error("Supply the repository directory");
        const fs::path repository = argv[1];
        auto pattern = (fs::temp_directory_path() / "opcbridge-native-install-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Cannot create test directory");
        temporary = buffer.data();
        const auto original = readText(repository / "redundancy/install-quorum-unit.sh");
        check(original.find("python3:python3") == std::string::npos);
        for (const std::string instance : {"peer", "witness"}) for (const bool enrolled : {false, true}) {
            const auto test = temporary / (instance + (enrolled ? "-enrolled" : "-fresh"));
            const auto units = test / "units", quorum = test / "quorum", prefix = test / "prefix";
            fs::create_directories(units); fs::create_directories(prefix / "bin"); fs::create_directories(prefix / "lib/redundancy/__pycache__");
            writeAtomic(prefix / "bin/opcbridge-redundancy-services", "#!/bin/sh\nexit 0\n", 0755);
            writeAtomic(prefix / "lib/redundancy/accounts.py", "retired runtime");
            writeAtomic(prefix / "lib/redundancy/__pycache__/accounts.cpython-313.pyc", "retired bytecode");
            writeAtomic(prefix / "lib/redundancy/user-note.txt", "preserve");
            fs::create_directories(quorum / instance);
            writeAtomic(quorum / instance / "member.key", "existing credential");
            if (enrolled) writeJson(quorum / instance / "etcd.json", {{"name", instance == "peer" ? "peer1" : "witness"}});
            auto source = original;
            replaceAll(source, "/etc/systemd/system", units.string()); replaceAll(source, "/etc/opcbridge-quorum", quorum.string());
            writeAtomic(test / "installer.sh", source);
            const auto response = command({"bash", "-eu", "-c",
                "source \"$1\"\nsystemctl() { printf '%s\\n' \"$*\"; }\ninstall_enrollment_service \"$2\" \"$3\" opcbridge 1 1\n",
                "native-install", (test / "installer.sh").string(), instance, prefix.string()});
            check(response.status == 0);
            const auto enrollment = readText(units / "opcbridge-enrollment.service");
            check(enrollment.find("opcbridge-redundancy-services\" enrollment --instance " + instance) != std::string::npos);
            check(enrollment.find("python") == std::string::npos);
            if (instance == "peer") {
                const auto peer = readText(units / "opcbridge-lab-screen-sync.service");
                check(peer.find("opcbridge-redundancy-services\" peer") != std::string::npos);
                check(peer.find("python") == std::string::npos);
                check((response.output.find("restart opcbridge-lab-screen-sync.service") != std::string::npos) == enrolled);
            }
            check(!fs::exists(prefix / "lib/redundancy/accounts.py"));
            check(!fs::exists(prefix / "lib/redundancy/__pycache__/accounts.cpython-313.pyc"));
            check(readText(prefix / "lib/redundancy/user-note.txt") == "preserve");
            check(readText(quorum / instance / "member.key") == "existing credential");
        }
        fs::remove_all(temporary);
        std::cout << checks << " native installer checks passed\n";
    } catch (const std::exception &error) { if (!temporary.empty()) fs::remove_all(temporary); std::cerr << error.what() << '\n'; return 1; }
}
