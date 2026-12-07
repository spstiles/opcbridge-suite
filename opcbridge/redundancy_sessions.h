#pragma once

#include "httplib.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <optional>
#include <stdexcept>
#include <string>

class RedundancySessions {
public:
    RedundancySessions(const char *socket, const char *host)
        : socket_(socket ? socket : ""), host_(host ? host : "") {}

    bool issuesFor(const httplib::Request &request) const
    {
        if (host_.empty()) return false;
        auto host = request.get_header_value("X-OPCBridge-Login-Host");
        if (host.empty()) host = request.get_header_value("Host");
        return host.substr(0, host.find(':')) == host_;
    }

    static bool isSharedToken(const std::string &token)
    {
        return token.compare(0, 3, "r1-") == 0;
    }

    static std::string digest(const std::string &text)
    {
        unsigned char bytes[EVP_MAX_MD_SIZE];
        unsigned int size = 0;
        if (EVP_Digest(text.data(), text.size(), bytes, &size, EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("Cannot hash shared session");
        static constexpr char digits[] = "0123456789abcdef";
        std::string result;
        result.reserve(size * 2);
        for (unsigned int i = 0; i < size; ++i) {
            result.push_back(digits[bytes[i] >> 4]);
            result.push_back(digits[bytes[i] & 15]);
        }
        return result;
    }

    std::optional<nlohmann::json> request(const std::string &token, const nlohmann::json &body) const
    {
        if (socket_.empty() || !isSharedToken(token) || token.size() != 67) return std::nullopt;
        httplib::Client client(socket_, 1);
        client.set_address_family(AF_UNIX);
        client.set_connection_timeout(0, 500000);
        client.set_read_timeout(9, 0);
        client.set_write_timeout(1, 0);
        try {
            const auto response = client.Post("/session/" + digest(token), body.dump(), "application/json");
            if (response && response->status == 200) return nlohmann::json::parse(response->body);
        } catch (const std::exception &) {
            // A shared token cannot fall back to a local session.
        }
        return std::nullopt;
    }

private:
    const std::string socket_, host_;
};
