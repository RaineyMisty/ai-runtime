#include <runtime/core.hpp>
#include <iostream>
int main() {
    runtime::Scheduler scheduler({2000, 1000, 1400, 1750, 2100, 1750});
    scheduler.enqueue({17, 2, 0, 5000});
    const auto next = scheduler.dispatch();
    if (!next || next->id != 17)
        return 1;
    std::cout << "dispatched " << next->id << '\n';
}
