// tcp_server: multithreaded epoll echo server.
//
//   ./tcp_server --port 9000 --io-threads 4 --http-port 9080  # dashboard at http://127.0.0.1:9080
//   ./tcp_server --io-threads 2 --workers 4 --work-us 50      # offload CPU work to a pool

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "net/server.hpp"

namespace {
void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [options]\n"
                 "  --bind ADDR         bind address (default 0.0.0.0)\n"
                 "  --port N            port (default 9000, 0 = ephemeral)\n"
                 "  --io-threads N      epoll event loops (default: #cores)\n"
                 "  --workers N         worker pool threads; 0 = handle inline (default 0)\n"
                 "  --work-us N         simulated CPU work per request in microseconds (default 0)\n"
                 "  --block-us N        simulated blocking call per request, e.g. a DB query (default 0)\n"
                 "  --queue N           worker queue bound (default 65536)\n"
                 "  --max-frame BYTES   max payload size (default 1048576)\n"
                 "  --stats SECONDS     print stats every N seconds (default 0 = off)\n"
                 "  --http-port N       serve the dashboard and /api/stats on this port (default off)\n"
                 "  --http-bind ADDR    dashboard bind address (default 127.0.0.1)\n"
                 "\n"
                 "Output is colored on a terminal; set NO_COLOR=1 to disable, FORCE_COLOR=1 to force.\n",
                 argv0);
}
}  // namespace

int main(int argc, char** argv) {
    net::ServerConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                usage(argv[0]);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--bind") cfg.bind_addr = next();
        else if (a == "--port") cfg.port = static_cast<std::uint16_t>(std::atoi(next()));
        else if (a == "--io-threads") cfg.io_threads = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--workers") cfg.worker_threads = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--work-us") cfg.work_us = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--block-us") cfg.block_us = static_cast<unsigned>(std::atoi(next()));
        else if (a == "--queue") cfg.worker_queue = static_cast<std::size_t>(std::atol(next()));
        else if (a == "--max-frame") cfg.max_frame = static_cast<std::uint32_t>(std::atol(next()));
        else if (a == "--stats") cfg.stats_interval_s = std::atof(next());
        else if (a == "--http-port") {
            cfg.http_enabled = true;
            cfg.http_port = static_cast<std::uint16_t>(std::atoi(next()));
        } else if (a == "--http-bind") cfg.http_bind = next();
        else {
            usage(argv[0]);
            return a == "-h" || a == "--help" ? 0 : 2;
        }
    }
    net::TcpServer server(cfg);
    server.start();
    server.run();
    return 0;
}
