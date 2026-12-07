#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <pthread.h>

#include "parser.h"
#include "datacenter.h"
#include "sessions.h"

int main(int argc, char **argv) {
    if (argc != 8) {
        fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpus> <num_cores> <max_clients> <register_fifo>\n", argv[0]);
        return 1;
    }

    size_t servers;
    size_t ram;
    size_t disk;
    double cpu;
    size_t num_cores;
    size_t max_clients;

    if (parse_size_t_arg(argv[1], &servers) != 0 ||
            parse_size_t_arg(argv[2], &ram) != 0 ||
            parse_size_t_arg(argv[3], &disk) != 0 ||
            parse_double_arg(argv[4], &cpu) != 0 ||
            parse_size_t_arg(argv[5], &num_cores) != 0 ||
            parse_size_t_arg(argv[6], &max_clients) != 0 ||
            num_cores == 0 || max_clients == 0) {
        fprintf(stderr, "Invalid command line arguments.\n");
        return 1;
    }

    // SIGINT and SIGTERM are blocked before any thread exists, so every thread
    // inherits the block. Only the main thread receives them (with sigwait,
    // inside server_run).
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    Resources resources = {
        .ram = ram,
        .disk = disk,
        .cpu = cpu
    };

    DataCenter dc;
    if (datacenter_init(&dc) != 0)
        return 1;

    int result = 1;

    if (datacenter_configure(&dc, servers, &resources, num_cores) != 0)
        goto cleanup;

    result = server_run(&dc, argv[7], max_clients);

cleanup:
    // Stops the waiter and releases the Data Center resources on every exit path.
    datacenter_destroy(&dc);
    return result;
}
