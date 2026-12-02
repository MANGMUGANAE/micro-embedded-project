#include "gpio.hpp"
#include "web_server.hpp"
#include <unistd.h>
#include <cstdio>
#include <ctime>
#include <thread>

double now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

int main() {
    Gpio left_buzzer(27, Gpio::kOutputLow);
    Gpio right_buzzer(22, Gpio::kOutputLow);
    if (!left_buzzer.ok() || !right_buzzer.ok()) return 1;

    // accept() blocks, so the page is served from its own thread. Nothing is
    // shared with the loop below, which is why no lock appears anywhere.
    std::thread(web::Run, 8080).detach();


    while (true) {
        
        usleep(100);
    }
}
