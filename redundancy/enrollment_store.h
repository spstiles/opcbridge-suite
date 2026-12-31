#pragma once

#include "native_common.h"
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <set>

namespace opcbridge::redundancy {
inline const std::vector<std::string> bundleFiles{"ca.crt", "member.crt", "member.key", "etcd.json"};

inline std::pair<std::string, std::string> parsePairingCode(std::string code)
{
    const auto first = code.find_first_not_of(" \r\n\t");
    if (first == std::string::npos) code.clear();
    else code = code.substr(first, code.find_last_not_of(" \r\n\t") - first + 1);
    static const std::regex pattern("[0-9a-f]{64}\\.[0-9a-f]{32}");
    if (!std::regex_match(code, pattern))
        throw std::invalid_argument("Enter the other server's complete pairing code from its Redundancy card, rather than an IP address.");
    return {code.substr(0, 64), code.substr(65)};
}

inline Json validateBundle(const std::string &instance, const Json &body, bool replacement = false)
{
    const auto member = body.at("member").get<std::string>();
    if ((instance == "peer" && member != "peer1" && member != "peer2") ||
        (instance == "witness" && member != "witness") || (instance != "peer" && instance != "witness"))
        throw std::invalid_argument("The selected machine has the wrong installation type.");
    const auto &files = body.at("files");
    if (!files.is_object() || files.size() != bundleFiles.size()) throw std::invalid_argument("Invalid enrollment bundle.");
    for (const auto &name : bundleFiles)
        if (!files.contains(name) || !files.at(name).is_string()) throw std::invalid_argument("Invalid enrollment bundle.");
    auto config = Json::parse(files.at("etcd.json").get<std::string>());
    const std::set<std::string> allowed{"name", "data-dir", "listen-peer-urls", "initial-advertise-peer-urls",
        "listen-client-urls", "advertise-client-urls", "initial-cluster", "initial-cluster-state", "initial-cluster-token",
        "client-transport-security", "peer-transport-security"};
    if (!config.is_object() || config.size() != allowed.size()) throw std::invalid_argument("Unsupported quorum configuration.");
    for (const auto &key : allowed) if (!config.contains(key)) throw std::invalid_argument("Unsupported quorum configuration.");
    if (config.at("name") != member || config.at("data-dir") != "/var/lib/opcbridge-quorum/" + instance)
        throw std::invalid_argument("Invalid quorum identity or storage path.");
    if (config.at("initial-cluster-state") != (replacement ? "existing" : "new") ||
        (replacement && !((instance == "peer" && body.value("purpose", "") == "replacement") ||
                         (instance == "witness" && body.value("purpose", "") == "witness-replacement"))) || !config.at("initial-cluster-token").is_string())
        throw std::invalid_argument("Unsupported quorum configuration.");
    const auto hosts = members(config);
    const std::set<std::string> unique{hosts.at("peer1"), hosts.at("peer2"), hosts.at("witness")};
    if (unique.size() != 3 || config.at("listen-peer-urls") != "https://" + hosts.at(member).get<std::string>() + ":2380" ||
        config.at("initial-advertise-peer-urls") != config.at("listen-peer-urls"))
        throw std::invalid_argument("Invalid quorum addresses.");
    for (const auto key : {"listen-client-urls", "advertise-client-urls"})
        if (config.at(key) != "https://127.0.0.1:2379") throw std::invalid_argument("Quorum clients must use the local TLS endpoint.");
    const Json tls{{"cert-file", "member.crt"}, {"key-file", "member.key"}, {"trusted-ca-file", "ca.crt"}, {"client-cert-auth", true}};
    for (const auto key : {"client-transport-security", "peer-transport-security"})
        if (config.at(key) != tls) throw std::invalid_argument("Quorum requires authenticated TLS.");
    return config;
}

inline void validateMemberCertificate(const fs::path &directory, const std::string &member, const std::string &address)
{
    const auto certText = readText(directory / "member.crt");
    const auto keyText = readText(directory / "member.key");
    std::unique_ptr<BIO, decltype(&BIO_free)> certInput(BIO_new_mem_buf(certText.data(), static_cast<int>(certText.size())), BIO_free);
    std::unique_ptr<BIO, decltype(&BIO_free)> keyInput(BIO_new_mem_buf(keyText.data(), static_cast<int>(keyText.size())), BIO_free);
    const auto noPassword = [](char *, int, int, void *) { return 0; };
    std::unique_ptr<X509, decltype(&X509_free)> certificate(certInput ? PEM_read_bio_X509(certInput.get(), nullptr, nullptr, nullptr) : nullptr, X509_free);
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(keyInput ? PEM_read_bio_PrivateKey(keyInput.get(), nullptr, noPassword, nullptr) : nullptr, EVP_PKEY_free);
    if (!certificate || !key || X509_check_private_key(certificate.get(), key.get()) != 1)
        throw std::invalid_argument("The quorum certificate and private key differ.");
    const auto subject = X509_get_subject_name(certificate.get());
    if (X509_NAME_entry_count(subject) != 1) throw std::invalid_argument("The quorum certificate has the wrong identity.");
    const auto entry = X509_NAME_get_entry(subject, 0);
    if (!entry || OBJ_obj2nid(X509_NAME_ENTRY_get_object(entry)) != NID_commonName)
        throw std::invalid_argument("The quorum certificate has the wrong identity.");
    const auto value = X509_NAME_ENTRY_get_data(entry);
    const std::string commonName(reinterpret_cast<const char *>(ASN1_STRING_get0_data(value)), static_cast<std::size_t>(ASN1_STRING_length(value)));
    if (commonName != member) throw std::invalid_argument("The quorum certificate has the wrong identity.");
    std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store(X509_STORE_new(), X509_STORE_free);
    std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(), X509_STORE_CTX_free);
    if (!store || !context || X509_STORE_load_locations(store.get(), (directory / "ca.crt").c_str(), nullptr) != 1 ||
        X509_STORE_CTX_init(context.get(), store.get(), certificate.get(), nullptr) != 1 ||
        X509_STORE_CTX_set_purpose(context.get(), X509_PURPOSE_SSL_SERVER) != 1 ||
        X509_verify_cert(context.get()) != 1 || X509_check_ip_asc(certificate.get(), address.c_str(), 0) != 1)
        throw std::invalid_argument("The quorum certificate is not valid for this member and address.");
}

class EnrollmentStore {
public:
    explicit EnrollmentStore(fs::path root, gid_t group) : root_(std::move(root)), group_(group) {}
    bool installed(const std::string &instance) const
    { validateInstance(instance); return fs::exists(root_ / instance / "etcd.json"); }

    static void validateCredentials(const std::string &instance, const Json &body, bool replacement = false)
    {
        const auto config = validateBundle(instance, body, replacement);
        auto pattern = (fs::temp_directory_path() / "opcbridge-credential-check-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not validate member credentials.");
        const fs::path directory(buffer.data());
        try {
            for (const auto &name : bundleFiles) writeAtomic(directory / name, body.at("files").at(name).get<std::string>());
            validateMemberCertificate(directory, config.at("name"), members(config).at(config.at("name").get<std::string>()));
            fs::remove_all(directory);
        } catch (...) { fs::remove_all(directory); throw; }
    }

    // Storage only: callers start services after this durable, fully validated commit.
    void install(const std::string &instance, const Json &body, bool replacement = false)
    {
        const auto config = validateBundle(instance, body, replacement);
        const auto member = config.at("name").get<std::string>();
        const auto &files = body.at("files");
        const auto destination = root_ / instance;
        if (fs::is_symlink(destination)) throw std::invalid_argument("The quorum directory must not be a symbolic link.");
        if (fs::exists(root_ / "role.env") && !installed(instance))
            throw std::invalid_argument("An existing redundancy role setup requires review before enrollment.");
        if (installed(instance)) {
            for (const auto &name : bundleFiles)
                if (fs::is_symlink(destination / name) || (name == "etcd.json" ? readJson(destination / name) != config : readText(destination / name) != files.at(name)))
                    throw std::invalid_argument("This machine is already enrolled in a different cluster.");
            return;
        }
        if (fs::exists(destination) && (!fs::is_directory(destination) || !fs::is_empty(destination)))
            throw std::invalid_argument("The quorum directory contains an earlier configuration.");
        const fs::path data(config.at("data-dir").get<std::string>());
        if (fs::exists(data) && (!fs::is_directory(data) || !fs::is_empty(data)))
            throw std::invalid_argument("Existing quorum data requires review before enrollment.");
        auto pattern = (root_ / ".enroll-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end()); buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("Could not prepare quorum membership.");
        const fs::path staging(buffer.data());
        try {
            for (const auto &name : bundleFiles) writeAtomic(staging / name, files.at(name).get<std::string>(), 0640);
            validateMemberCertificate(staging, member, members(config).at(member));
            if (chown(staging.c_str(), static_cast<uid_t>(-1), group_) || chmod(staging.c_str(), 0750))
                throw std::runtime_error("Could not protect quorum membership.");
            for (const auto &name : bundleFiles)
                if (chown((staging / name).c_str(), static_cast<uid_t>(-1), group_))
                    throw std::runtime_error("Could not protect quorum credentials.");
            syncDirectory(staging);
            if (fs::exists(destination)) fs::remove(destination);
            fs::rename(staging, destination);
            syncDirectory(root_);
        } catch (...) { fs::remove_all(staging); throw; }
    }

private:
    static void validateInstance(const std::string &instance)
    { if (instance != "peer" && instance != "witness") throw std::invalid_argument("Invalid installation type."); }
    fs::path root_;
    gid_t group_;
};
} // namespace opcbridge::redundancy
