#include "config.hpp"
#include <atomic>
#include <fstream>
#include <iostream>
#include <mutex>
#include <runtime_agent.hpp>
#include <thread>
using namespace rt;
using namespace std::chrono;
using namespace std::chrono_literals;
int main(int argc, char **argv) {
    try {
        bool v2 = argc == 7 && string(argv[6]) == "v2";
        require(argc == 6 || v2,
                "runtime-bench BASE CLIENT_TOKEN_FILE RATE_PER_S REQUESTS WORKERS [v2]");
        string token = read_file(argv[2]);
        while (!token.empty() && std::isspace(static_cast<unsigned char>(token.back())))
            token.pop_back();
        double rate = std::stod(argv[3]);
        int count = std::stoi(argv[4]), threads = std::stoi(argv[5]);
        require(rate > 0 && rate <= 100000 && count > 0 && count <= 10000000 && threads > 0 &&
                    threads <= 128,
                "range");
        std::atomic_int index{}, errors{};
        std::mutex output;
        string run = std::to_string(utc());
        auto start = steady_clock::now() + 200ms;
        std::cout << "index,scheduled_ms,send_ms,receipt_ms,result_ms,ack_ms,status\n";
        std::vector<std::jthread> workers;
        auto elapsed = [&] {
            return duration<double, std::milli>(steady_clock::now() - start).count();
        };
        for (int w = 0; w < threads; ++w)
            workers.emplace_back([&] {
                runtime_agent::Client client(argv[1], token);
                for (;;) {
                    int i = index++;
                    if (i >= count)
                        break;
                    double scheduled = i * 1000. / rate;
                    std::this_thread::sleep_until(start + duration_cast<steady_clock::duration>(
                                                              duration<double, std::milli>(scheduled)));
                    double sent = elapsed(), receipt = -1, result = -1, ack = -1;
                    string state = "generator_overload";
                    try {
                        if (sent - scheduled < 100) {
                            auto key = "bench-" + run + "-" + std::to_string(i);
                            if (v2) {
                                auto done = client.infer({{"instruction", "Echo"},
                                                          {"input", "probe"},
                                                          {"output", {{"mode", "text"}}}},
                                                         key);
                                result = elapsed();
                                state = done.at("state");
                            } else {
                                auto task = client.task(key, {{"actions", J::array({"ok"})},
                                                              {"read_set", J::object()},
                                                              {"material", "probe"}});
                                string id = task.at("task_id");
                                receipt = elapsed();
                                for (;;) {
                                    auto response = client.request("GET", "/v1/tasks/" + id);
                                    state = response.at("state");
                                    if (state == "AwaitingCommit") {
                                        result = elapsed();
                                        client.ack(id, {{"status", "accepted"}, {"commit_ref", key}});
                                        ack = elapsed();
                                        state = "accepted";
                                        break;
                                    }
                                    if (state == "Expired" || state == "Failed" ||
                                        elapsed() - sent > 60000)
                                        break;
                                    std::this_thread::sleep_for(20ms);
                                }
                            }
                        }
                    } catch (...) {
                        state = "error";
                    }
                    if (state != "accepted" && state != "Completed")
                        ++errors;
                    std::lock_guard lock(output);
                    std::cout << i << ',' << scheduled << ',' << sent << ',' << receipt << ',' << result
                              << ',' << ack << ',' << state << '\n';
                }
            });
        workers.clear();
        return errors ? 2 : 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
