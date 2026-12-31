#pragma once
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#error "Native redundancy HTTP requires OpenSSL support"
#endif
#include "../opcbridge/httplib.h"
#include "enrollment_store.h"
#include <optional>
#include <tuple>
#include <openssl/crypto.h>
#include <openssl/x509.h>

namespace opcbridge::redundancy {
struct HttpReply { int status; Json body; };
struct ServiceError : std::runtime_error {
    ServiceError(int code, const std::string &message) : std::runtime_error(message), status(code) {}
    int status;
};
inline std::string urlEncode(const std::string &text)
{
    std::string result; constexpr char digits[] = "0123456789ABCDEF";
    for (unsigned char value : text) {
        if ((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
            (value >= '0' && value <= '9') || value == '-' || value == '_' || value == '.' || value == '~') result += static_cast<char>(value);
        else { result += '%'; result += digits[value >> 4]; result += digits[value & 15]; }
    }
    return result;
}
inline void jsonReply(httplib::Response &response, const Json &body, int status = 200)
{
    response.status = status;
    response.set_header("Cache-Control", "no-store");
    response.set_content(body.dump(), "application/json");
}
inline bool constantEqual(const std::string &first, const std::string &second)
{ return first.size() == second.size() && CRYPTO_memcmp(first.data(), second.data(), first.size()) == 0; }

inline std::string certificateCommonName(X509 *certificate)
{
    if (!certificate) return {};
    const auto subject = X509_get_subject_name(certificate);
    if (X509_NAME_entry_count(subject) != 1) return {};
    const auto entry = X509_NAME_get_entry(subject, 0);
    if (!entry || OBJ_obj2nid(X509_NAME_ENTRY_get_object(entry)) != NID_commonName) return {};
    const auto value = X509_NAME_ENTRY_get_data(entry);
    return {reinterpret_cast<const char *>(ASN1_STRING_get0_data(value)), static_cast<std::size_t>(ASN1_STRING_length(value))};
}
inline std::string certificateFingerprint(X509 *certificate)
{
    if (!certificate) throw std::invalid_argument("The peer did not present a certificate.");
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int length = 0;
    if (X509_digest(certificate, EVP_sha256(), digest, &length) != 1) throw std::runtime_error("Could not fingerprint peer certificate.");
    std::string result; constexpr char digits[] = "0123456789abcdef";
    for (unsigned int i = 0; i < length; ++i) { result += digits[digest[i] >> 4]; result += digits[digest[i] & 15]; }
    return result;
}

template<class Client>
HttpReply httpRequest(Client &client, const std::string &method, const std::string &path,
                      const Json &body = nullptr, const httplib::Headers &headers = {}, int timeout = 100,
                      std::size_t maximum = 16 * 1024 * 1024)
{
    client.set_connection_timeout(3);
    client.set_read_timeout(timeout);
    client.set_write_timeout(15);
    client.set_follow_location(false);
    client.set_decompress(false);
    if (method != "GET" && method != "POST" && method != "PUT") throw std::invalid_argument("Unsupported HTTP action.");
    httplib::Request request;
    request.method = method; request.path = path; request.headers = headers;
    if (method != "GET") { request.body = body.dump(); request.set_header("Content-Type", "application/json"); }
    std::string received;
    bool oversized = false;
    request.content_receiver = [&](const char *data, std::size_t size, std::uint64_t, std::uint64_t) {
        if (size > maximum || received.size() > maximum - size) { oversized = true; return false; }
        received.append(data, size); return true;
    };
    const auto result = client.send(request);
    if (oversized) throw std::runtime_error("Peer response exceeds the size limit.");
    if (!result) throw std::runtime_error("The peer did not respond. Verify both services are running.");
    return {result->status, Json::parse(received)};
}
inline Json requireSuccess(const HttpReply &response)
{
    if (response.status < 200 || response.status >= 300 ||
        (response.body.is_object() && response.body.contains("ok") && response.body.at("ok") == false))
        throw std::invalid_argument(response.body.value("error", std::string("The peer rejected the request.")));
    return response.body;
}
inline HttpReply loopbackRequest(int port, const std::string &method, const std::string &path,
                                const Json &body = nullptr, const httplib::Headers &headers = {}, int timeout = 100)
{ httplib::Client client("127.0.0.1", port); return httpRequest(client, method, path, body, headers, timeout); }
inline HttpReply unixRequest(const fs::path &socket, const std::string &method, const std::string &path, const Json &body = nullptr)
{ httplib::Client client(socket.string(), 1); client.set_address_family(AF_UNIX); return httpRequest(client, method, path, body); }

inline Json bootstrapRequest(const std::string &address, const std::optional<std::string> &code,
                             const std::string &path, const Json &body = nullptr, int port = 2383)
{
    const auto host = ipv4(address);
    std::string fingerprint, token;
    if (code) std::tie(fingerprint, token) = parsePairingCode(*code);
    if (path != "/identity" && path != "/enroll" && path != "/replacement-enroll" && path != "/witness-replacement-enroll") throw std::invalid_argument("Unsupported enrollment action.");
    if (path == "/replacement-enroll" && !code) throw std::invalid_argument("Replacement enrollment requires the new server's pairing code.");
    httplib::SSLClient client(host, port);
    if (code) {
        client.set_server_certificate_verifier([fingerprint](SSL *connection) {
            std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
            return certificate && constantEqual(certificateFingerprint(certificate.get()), fingerprint)
                ? httplib::CertificateAccepted : httplib::CertificateRejected;
        });
    } else {
        // Initial witness enrollment is deliberately open; enrolled quorum traffic uses mutual TLS.
        client.enable_server_certificate_verification(false);
    }
    httplib::Headers headers;
    if (code) headers.emplace("Authorization", "Bearer " + token);
    return requireSuccess(httpRequest(client, body.is_null() ? "GET" : "POST", path, body, headers, 100, 256 * 1024));
}

inline bool enrolledCertificateAllowed(const fs::path &directory, X509 *certificate, const std::string &member)
{
    if (certificateCommonName(certificate) != member) return false;
    const auto registry = directory.parent_path() / "peer-identities.json";
    // Older installations have only CA authentication until the recovery update
    // installs the roster. Once present, a missing/corrupt identity fails closed.
    if (!fs::exists(registry)) return true;
    try {
        const auto identities = readJson(registry);
        return constantEqual(identities.at(member).get<std::string>(), certificateFingerprint(certificate));
    } catch (const std::exception &) { return false; }
}

inline bool quorumMemberAvailable(const fs::path &directory, const std::string &address,
                                  const std::string &member, int port = 2380)
{
    httplib::SSLClient client(address, port, (directory / "member.crt").string(), (directory / "member.key").string());
    client.set_ca_cert_path((directory / "ca.crt").string());
    client.set_server_certificate_verifier([member, directory](SSL *connection) {
        std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
        return enrolledCertificateAllowed(directory, certificate.get(), member) ? httplib::NoDecisionMade : httplib::CertificateRejected;
    });
    // The client API is loopback-only. Probe etcd's read-only peer version endpoint.
    const auto response = httpRequest(client, "GET", "/version", nullptr, {}, 2, 4096);
    return response.status == 200 && response.body.contains("etcdserver") &&
        response.body["etcdserver"].is_string() && !response.body["etcdserver"].get<std::string>().empty();
}
inline HttpReply authenticatedPeerRequest(const fs::path &directory, const std::string &address,
                                         const std::string &method, const std::string &path,
                                         const Json &body = nullptr, const httplib::Headers &headers = {},
                                         int timeout = 100, int port = 2381)
{
    const auto config = readJson(directory / "etcd.json");
    const auto member = config.at("name").get<std::string>();
    if (member != "peer1" && member != "peer2") throw std::invalid_argument("A peer bundle is required.");
    const auto other = member == "peer1" ? "peer2" : "peer1";
    if (members(config).at(other) != ipv4(address)) throw std::invalid_argument("The request must target the other enrolled server.");
    httplib::SSLClient client(address, port, (directory / "member.crt").string(), (directory / "member.key").string());
    client.set_ca_cert_path((directory / "ca.crt").string());
    client.set_server_certificate_verifier([other, directory](SSL *connection) {
        std::unique_ptr<X509, decltype(&X509_free)> certificate(SSL_get1_peer_certificate(connection), X509_free);
        return enrolledCertificateAllowed(directory, certificate.get(), other) ? httplib::NoDecisionMade : httplib::CertificateRejected;
    });
    return httpRequest(client, method, path, body, headers, timeout);
}
} // namespace opcbridge::redundancy
