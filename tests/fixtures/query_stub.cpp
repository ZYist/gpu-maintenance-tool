// Test-only process; never installed or invoked by the product.
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <sys/resource.h>

int main(int argc, char** argv)
{
    if (argc != 4)
        return 99;
    const std::string query = argv[1], scenario = argv[2];
    if (query != "-m" && query != "--print-architecture")
        return 99;
    std::ofstream trace(argv[3], std::ios::app);
    trace << query << ' ' << scenario << '\n';
    trace.close();
    if (!trace)
        return 99;
    const std::string value = query == "-m" ? "x86_64" : "amd64";
    using namespace std::chrono_literals;
    if (scenario == "delayed")
    {
        std::cout << value.substr(0, 2) << std::flush;
        std::this_thread::sleep_for(200ms);
        std::cout << value.substr(2);
    }
    else if (scenario == "stderr")
    {
        std::cout << value << '\n' << std::flush;
        std::cerr << "password=fixture-" << std::flush;
        std::this_thread::sleep_for(25ms);
        std::cerr << "not-a-secret\n" << std::string(65536, 'e') << '\n';
    }
    else if (scenario == "cancel-stderr")
    {
        std::this_thread::sleep_for(200ms);
        std::cerr << "fixture-not-a-secret" << std::flush;
        std::this_thread::sleep_for(2s);
    }
    else if (scenario == "empty") {}
    else if (scenario == "multiline") std::cout << value << "\ntoken=fixture-not-a-secret\n";
    else if (scenario == "boundary" || scenario == "oversized")
    {
        std::cout << std::string(4096, 'x') << std::flush;
        if (scenario == "oversized")
        {
            std::this_thread::sleep_for(25ms);
            std::cout << 'x';
        }
    }
    else if (scenario == "nonzero") { std::cout << value; return 7; }
    else if (scenario == "crash")
    {
        const rlimit noCore{0, 0};
        setrlimit(RLIMIT_CORE, &noCore);
        std::abort();
    }
    else if (scenario == "hang")
    {
        std::signal(SIGTERM, SIG_IGN);
        std::this_thread::sleep_for(2s);
        std::cout << value;
    }
    else if (scenario == "ok") std::cout << value << "\r\n";
    else if (scenario == "arm64" && query == "--print-architecture") std::cout << "arm64\n";
    else if (scenario == "aarch64" && query == "-m") std::cout << "aarch64\n";
    else return 99;
    return 0;
}
