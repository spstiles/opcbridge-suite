// Included by role.cpp after the lab etcd client helpers.

std::string encodeSession(const Json &session)
{
    const auto input = session.dump();
    std::string output(4 * ((input.size() + 2) / 3) + 1, '\0');
    const auto size = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(output.data()),
        reinterpret_cast<const unsigned char *>(input.data()), static_cast<int>(input.size()));
    output.resize(size);
    return output;
}

Millis wallMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

bool validSessionDigest(const std::string &digest)
{
    return digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos;
}

int runSessionBroker(const Etcd &etcd, const fs::path &socket)
{
    // systemd supplies a private root-owned directory shared with the bridge's group.
    if (!socket.is_absolute()) throw std::runtime_error("The session socket path must be absolute");
    httplib::Server server;
    server.set_address_family(AF_UNIX);
    server.set_payload_max_length(4096);
    server.set_read_timeout(2);
    server.set_write_timeout(2);
    server.new_task_queue = [] { return new httplib::ThreadPool(4, 32); };
    server.Post(R"(/session/([0-9a-f]{64}))", [&](const httplib::Request &request, httplib::Response &response) {
        auto reply = [&](int status, const Json &body) {
            response.status = status;
            response.set_content(body.dump(), "application/json");
        };
        try {
            const auto body = Json::parse(request.body);
            const auto operation = body.at("operation").get<std::string>();
            const std::string key = "/opcbridge/lab/sessions/" + request.matches[1].str();
            if (operation == "logout") {
                etcd.request({"del", key});
                reply(200, {{"ok", true}});
                return;
            }
            if (operation == "create") {
                const auto username = body.at("username").get<std::string>();
                const auto identity = body.at("identity").get<std::string>();
                const auto idle = body.at("idle_seconds").get<Millis>();
                if (username.empty() || username.size() > 256 || !validSessionDigest(identity) || idle < 0 ||
                    idle > 315360000) {
                    reply(400, {{"ok", false}});
                    return;
                }
                const auto session = Json{{"username", username}, {"identity", identity},
                                          {"idle_seconds", idle}, {"activity_ms", wallMillis()}};
                // Keep no-timeout sessions until logout, as in standalone mode.
                const auto lease = idle ? number(etcd.request({"lease", "grant", std::to_string(idle + 20)}), "ID") : 0;
                if (idle && !lease) throw std::runtime_error("No session lease");
                const auto stored = etcd.request({"txn"}, revisionMatches(key.c_str(), Json::object()) +
                    "\nput " + key + " " + encodeSession(session) + " --lease=" + leaseArgument(lease) + "\n\n\n");
                reply(stored.value("succeeded", false) ? 200 : 409, {{"ok", stored.value("succeeded", false)}});
                return;
            }
            if (operation != "read" && operation != "touch") {
                reply(400, {{"ok", false}});
                return;
            }
            const auto read = etcd.request({"get", key, "--consistency=l"});
            const auto rows = read.value("kvs", Json::array());
            if (rows.empty()) {
                reply(404, {{"ok", false}});
                return;
            }
            const auto &row = rows.front();
            // etcdctl wraps the already encoded transaction value in JSON base64.
            auto session = Json::parse(decode(value(row)));
            const auto idle = number(session, "idle_seconds");
            const auto now = wallMillis();
            const auto elapsed = now - number(session, "activity_ms");
            if (idle && elapsed >= idle * 1000) {
                reply(404, {{"ok", false}});
                return;
            }
            if (operation == "touch") {
                if (body.at("identity") != session.at("identity")) {
                    reply(404, {{"ok", false}});
                    return;
                }
                // Bound background activity writes. Expiry is still checked against the stored activity.
                if (elapsed >= 1000) {
                    const auto lease = number(row, "lease");
                    if (lease && number(etcd.request({"lease", "keep-alive", "--once", leaseArgument(lease)}), "TTL") <= 0) {
                        reply(404, {{"ok", false}});
                        return;
                    }
                    session["activity_ms"] = now;
                    // A logout or expiry that wins this race must never recreate the key.
                    const auto updated = etcd.request({"txn"}, revisionMatches(key.c_str(), row) +
                        "\nput " + key + " " + encodeSession(session) + " --lease=" + leaseArgument(lease) + "\n\n\n");
                    if (!updated.value("succeeded", false)) {
                        // Another in-flight request may have refreshed the same key.
                        const auto latest = etcd.request({"get", key, "--consistency=l"}).value("kvs", Json::array());
                        if (latest.empty()) {
                            reply(404, {{"ok", false}});
                            return;
                        }
                        session = Json::parse(decode(value(latest.front())));
                        if (session.at("identity") != body.at("identity")) {
                            reply(404, {{"ok", false}});
                            return;
                        }
                    }
                }
            }
            reply(200, session);
        } catch (const std::exception &) {
            reply(503, {{"ok", false}});
        }
    });
    // The directory is dedicated to this service; do not remove unrelated files.
    fs::remove(socket);
    // httplib uses port zero for TCP auto-allocation, even with an AF_UNIX listener.
    if (!server.bind_to_port(socket.string(), 1) || chmod(socket.c_str(), 0660) != 0)
        throw std::runtime_error("Cannot bind the local session socket");
    return server.listen_after_bind() ? 0 : 1;
}
