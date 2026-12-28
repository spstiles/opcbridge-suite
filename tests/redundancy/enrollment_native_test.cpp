#include "../../redundancy/enrollment_store.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("Native enrollment check failed: " + std::to_string(checks)); }
template<class Function> void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }

int main()
{
    fs::path temporary;
    try {
        std::string pattern = (fs::temp_directory_path() / "opcbridge-native-enrollment-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Cannot create test directory");
        temporary = buffer.data();
        const auto certificates = temporary / "certificates"; fs::create_directory(certificates);
        checkedCommand({"openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj", "/CN=Test CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign",
            "-keyout", "ca.key", "-out", "ca.crt"}, certificates);
        checkedCommand({"openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=peer1",
            "-keyout", "member.key", "-out", "member.csr"}, certificates);
        writeAtomic(certificates / "extensions", "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=IP:192.0.2.1\n");
        checkedCommand({"openssl", "x509", "-req", "-in", "member.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial",
            "-out", "member.crt", "-days", "1", "-sha256", "-extfile", "extensions"}, certificates);
        const Json tls{{"cert-file", "member.crt"}, {"key-file", "member.key"}, {"trusted-ca-file", "ca.crt"}, {"client-cert-auth", true}};
        const Json config{{"name", "peer1"}, {"data-dir", "/var/lib/opcbridge-quorum/peer"},
            {"listen-peer-urls", "https://192.0.2.1:2380"}, {"initial-advertise-peer-urls", "https://192.0.2.1:2380"},
            {"listen-client-urls", "https://127.0.0.1:2379"}, {"advertise-client-urls", "https://127.0.0.1:2379"},
            {"initial-cluster", "peer1=https://192.0.2.1:2380,peer2=https://192.0.2.2:2380,witness=https://192.0.2.3:2380"},
            {"initial-cluster-state", "new"}, {"initial-cluster-token", "test-cluster"},
            {"client-transport-security", tls}, {"peer-transport-security", tls}};
        Json bundle{{"member", "peer1"}, {"files", {{"ca.crt", readText(certificates / "ca.crt")},
            {"member.crt", readText(certificates / "member.crt")}, {"member.key", readText(certificates / "member.key")}, {"etcd.json", config.dump()}}}};
        for (const auto &code : {std::string{}, std::string("192.168.217.145"), std::string("a.b.c")}) rejected([&] { parsePairingCode(code); });
        check(parsePairingCode(std::string(64, 'a') + "." + std::string(32, 'b')).second == std::string(32, 'b'));
        rejected([&] { validateBundle("witness", bundle); });
        auto unsafe = bundle; unsafe["files"]["../outside"] = "bad";
        rejected([&] { validateBundle("peer", unsafe); });
        auto invalidConfig = config; invalidConfig["data-dir"] = "/tmp/untrusted";
        unsafe = bundle; unsafe["files"]["etcd.json"] = invalidConfig.dump();
        rejected([&] { validateBundle("peer", unsafe); });
        validateMemberCertificate(certificates, "peer1", "192.0.2.1"); ++checks;
        rejected([&] { validateMemberCertificate(certificates, "peer2", "192.0.2.1"); });
        rejected([&] { validateMemberCertificate(certificates, "peer1", "192.0.2.2"); });
        const auto state = temporary / "state"; fs::create_directory(state);
        EnrollmentStore store(state, getgid());
        check(!store.installed("peer"));
        store.install("peer", bundle);
        check(store.installed("peer"));
        check(readText(state / "peer/member.key") == bundle["files"]["member.key"]);
        store.install("peer", bundle); ++checks;
        unsafe = bundle; invalidConfig = config; invalidConfig["initial-cluster-token"] = "different";
        unsafe["files"]["etcd.json"] = invalidConfig.dump();
        rejected([&] { store.install("peer", unsafe); });
        check(readJson(state / "peer/etcd.json") == config);
        const auto corruptState = temporary / "corrupt"; fs::create_directory(corruptState);
        EnrollmentStore corrupt(corruptState, getgid());
        unsafe = bundle; unsafe["files"]["member.key"] = readText(certificates / "ca.key");
        rejected([&] { corrupt.install("peer", unsafe); });
        check(!corrupt.installed("peer"));
        check(fs::is_empty(corruptState));
        fs::remove_all(temporary);
        std::cout << checks << " native enrollment checks passed\n";
    } catch (const std::exception &error) {
        if (!temporary.empty()) fs::remove_all(temporary);
        std::cerr << error.what() << '\n'; return 1;
    }
}
