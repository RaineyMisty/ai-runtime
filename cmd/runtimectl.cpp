#include "config.hpp"
#include <iostream>
#include <runtime_agent.hpp>
int main(int argc, char **argv) {
    using namespace rt;
    try {
        require(
            argc == 3,
            "usage: runtimectl validate|diagnose|pause|resume|drain|reload|checkpoint|ready CONFIG");
        auto c = config(argv[2]);
        string op = argv[1];
        if (op == "validate") {
            std::cout << "valid\n";
            return 0;
        }
        if (op == "ready") {
            auto [host, port] = address(c["interface"]["listen"]);
            httplib::Client client(host == "0.0.0.0" ? "127.0.0.1" : host, port);
            client.set_connection_timeout(0, 300000);
            client.set_read_timeout(1, 0);
            client.set_write_timeout(1, 0);
            auto r = client.Get("/readyz");
            return r && r->status == 200 ? 0 : 1;
        }
        auto secret = J::parse(read_file(c["interface"]["credential_file"])).at("admin");
        runtime_agent::Client client("http://" + c["interface"]["admin"].get<string>(), secret);
        std::cout << client.request("POST", "/admin/" + op).dump(2) << '\n';
    } catch (const J::exception &) {
        std::cerr << "invalid configuration\n";
        return 1;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
