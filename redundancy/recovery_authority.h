#pragma once
#include "enrollment_store.h"

namespace opcbridge::redundancy {
// Recovery signing material is kept outside the service-group-readable quorum
// bundle. It is never returned by enrollment status or a browser-facing API.
class RecoveryAuthority {
public:
    explicit RecoveryAuthority(fs::path root) : root_(std::move(root)) {}
    static void validate(const Json &material, const std::string &expectedCa)
    {
        if (!material.is_object() || material.size() != 3 || material.at("ca_certificate") != expectedCa ||
            !material.at("ca_private_key").is_string()) throw std::invalid_argument("Recovery credentials do not match this cluster.");
        const auto caText = material.at("ca_certificate").get<std::string>();
        const auto keyText = material.at("ca_private_key").get<std::string>();
        auto ca = certificate(caText);
        std::unique_ptr<BIO, decltype(&BIO_free)> input(BIO_new_mem_buf(keyText.data(), static_cast<int>(keyText.size())), BIO_free);
        const auto noPassword = [](char *, int, int, void *) { return 0; };
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(input ? PEM_read_bio_PrivateKey(input.get(), nullptr, noPassword, nullptr) : nullptr, EVP_PKEY_free);
        if (!ca || !key || X509_check_ca(ca.get()) <= 0 || X509_check_private_key(ca.get(), key.get()) != 1)
            throw std::invalid_argument("Recovery signing credentials are invalid.");
        validateRoster(caText, material.at("member_certificates"));
    }
    static void validateRoster(const std::string &caText, const Json &roster)
    {
        auto ca = certificate(caText);
        if (!ca || X509_check_ca(ca.get()) <= 0) throw std::invalid_argument("The quorum CA is invalid.");
        if (!roster.is_object() || roster.size() != 3) throw std::invalid_argument("Recovery member identities are incomplete.");
        std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store(X509_STORE_new(), X509_STORE_free);
        if (!store || X509_STORE_add_cert(store.get(), ca.get()) != 1) throw std::runtime_error("Could not validate recovery credentials.");
        for (const auto &member : {"peer1", "peer2", "witness"}) {
            auto cert = certificate(roster.at(member).get<std::string>());
            std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(), X509_STORE_CTX_free);
            if (!cert || !context || X509_STORE_CTX_init(context.get(), store.get(), cert.get(), nullptr) != 1)
                throw std::invalid_argument("Recovery member certificate is invalid.");
            // Expired leaf certificates must still be retained so their serials
            // can be revoked when a failed server is replaced.
            X509_VERIFY_PARAM_set_flags(X509_STORE_CTX_get0_param(context.get()), X509_V_FLAG_NO_CHECK_TIME);
            const auto subject = X509_get_subject_name(cert.get());
            char name[32]{};
            if (X509_NAME_get_text_by_NID(subject, NID_commonName, name, sizeof(name)) <= 0 ||
                std::string(name) != member || X509_NAME_entry_count(subject) != 1 || X509_verify_cert(context.get()) != 1)
                throw std::invalid_argument("Recovery member certificate has the wrong identity.");
        }
    }

    void install(const Json &material, const std::string &expectedCa)
    {
        validate(material, expectedCa);
        const auto directory = root_ / "recovery";
        if (fs::is_symlink(directory) || fs::is_symlink(directory / "authority.json"))
            throw std::invalid_argument("Recovery storage must not be a symbolic link.");
        if (fs::exists(directory / "authority.json")) {
            if (readJson(directory / "authority.json") != material)
                throw std::invalid_argument("Different recovery credentials require an explicit replacement operation.");
        }
        fs::create_directories(directory);
        if (chmod(directory.c_str(), 0700)) throw std::runtime_error("Could not protect recovery credentials.");
        writeJson(directory / "authority.json", material);
        if (chmod((directory / "authority.json").c_str(), 0600)) throw std::runtime_error("Could not protect recovery credentials.");
        syncDirectory(directory);
        writeJson(root_ / "peer-identities.json", fingerprints(material));
        syncDirectory(root_);
    }
    static Json fingerprints(const Json &material)
    {
        Json result = Json::object();
        for (const auto &entry : material.at("member_certificates").items()) {
            auto cert = certificate(entry.value().get<std::string>());
            unsigned char digest[EVP_MAX_MD_SIZE]{}; unsigned int count = 0;
            if (!cert || X509_digest(cert.get(), EVP_sha256(), digest, &count) != 1)
                throw std::invalid_argument("Could not identify recovery member certificate.");
            constexpr char digits[] = "0123456789abcdef";
            std::string value;
            for (unsigned int i = 0; i < count; ++i) { value += digits[digest[i] >> 4]; value += digits[digest[i] & 15]; }
            result[entry.key()] = value;
        }
        return result;
    }
    Json load(const std::string &expectedCa) const
    {
        if (fs::is_symlink(root_ / "recovery")) throw std::invalid_argument("Recovery storage must not be a symbolic link.");
        const auto file = root_ / "recovery/authority.json";
        struct stat directoryInfo{}, info{};
        if (lstat((root_ / "recovery").c_str(), &directoryInfo) || !S_ISDIR(directoryInfo.st_mode) ||
            (directoryInfo.st_mode & 0077) || directoryInfo.st_uid != geteuid() ||
            lstat(file.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_nlink != 1 || (info.st_mode & 0077) || info.st_uid != geteuid())
            throw std::invalid_argument("Protected recovery credentials are unavailable.");
        const auto material = readJson(file); validate(material, expectedCa);
        if (readJson(root_ / "peer-identities.json") != fingerprints(material))
            throw std::invalid_argument("Recovery member identities require synchronization.");
        return material;
    }
    void installReplacement(const Json &material, const std::string &member, const std::string &retiredCertificate, const std::string &expectedCa)
    {
        validate(material, expectedCa);
        const auto file = root_ / "recovery/authority.json";
        struct stat info{};
        if (fs::is_symlink(root_ / "recovery") || lstat(file.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_uid != geteuid() || (info.st_mode & 0077))
            throw std::invalid_argument("Protected recovery credentials are unavailable.");
        auto current = readJson(file); validate(current, expectedCa);
        const auto own = readJson(root_ / "peer/etcd.json").at("name").get<std::string>();
        if ((member != "peer1" && member != "peer2" && member != "witness") || own == member || current.at("ca_private_key") != material.at("ca_private_key"))
            throw std::invalid_argument("Replacement cannot change the survivor's signing identity.");
        for (const auto name : {"peer1", "peer2", "witness"}) {
            const auto before = current.at("member_certificates").at(name), after = material.at("member_certificates").at(name);
            if ((name != member && before != after) || (name == member && before != retiredCertificate && before != after))
                throw std::invalid_argument("Recovery identities changed since replacement was prepared.");
        }
        writeJson(file, material);
        writeJson(root_ / "peer-identities.json", fingerprints(material));
        syncDirectory(file.parent_path()); syncDirectory(root_);
    }
    Json issue(const std::string &member, const std::string &address, const std::string &expectedCa) const
    {
        if (member != "peer1" && member != "peer2" && member != "witness") throw std::invalid_argument("Choose an enrolled quorum member to replace.");
        const auto host = ipv4(address);
        in_addr ip{}; inet_pton(AF_INET, host.c_str(), &ip); const auto number = ntohl(ip.s_addr);
        if ((number >> 24) == 0 || (number >> 24) == 127 || (number >> 28) >= 14) throw std::invalid_argument("Use the replacement server's network address.");
        auto material = load(expectedCa);
        auto pattern = (root_ / "recovery/.issue-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not prepare replacement credentials.");
        const fs::path directory(buffer.data());
        try {
            writeAtomic(directory / "ca.crt", expectedCa);
            writeAtomic(directory / "ca.key", material.at("ca_private_key"));
            checkedCommand({"openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=" + member,
                "-keyout", "member.key", "-out", "member.csr"}, directory);
            writeAtomic(directory / "extensions", "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth,clientAuth\nsubjectAltName=IP:" + host + ",IP:127.0.0.1\n");
            checkedCommand({"openssl", "x509", "-req", "-in", "member.csr", "-CA", "ca.crt", "-CAkey", "ca.key",
                "-set_serial", "0x" + randomHex(16), "-out", "member.crt", "-days", "90", "-sha256", "-extfile", "extensions"}, directory);
            validateMemberCertificate(directory, member, host);
            material["member_certificates"][member] = readText(directory / "member.crt");
            validate(material, expectedCa);
            const Json result{{"member", member}, {"address", host}, {"certificate", readText(directory / "member.crt")},
                {"private_key", readText(directory / "member.key")}, {"recovery", material}};
            fs::remove_all(directory); syncDirectory(directory.parent_path()); return result;
        } catch (...) { fs::remove_all(directory); throw; }
    }
    bool available(const std::string &expectedCa) const
    { try { load(expectedCa); return true; } catch (const std::exception &) { return false; } }
    static Json fromInitialCluster(const fs::path &directory)
    {
        Json roster = Json::object();
        for (const auto &member : {"peer1", "peer2", "witness"}) roster[member] = readText(directory / member / "member.crt");
        return {{"ca_certificate", readText(directory / "ca.crt")}, {"ca_private_key", readText(directory / "ca.key")}, {"member_certificates", roster}};
    }
private:
    static std::unique_ptr<X509, decltype(&X509_free)> certificate(const std::string &text)
    {
        std::unique_ptr<BIO, decltype(&BIO_free)> input(BIO_new_mem_buf(text.data(), static_cast<int>(text.size())), BIO_free);
        return {input ? PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr) : nullptr, X509_free};
    }
    fs::path root_;
};
} // namespace opcbridge::redundancy
