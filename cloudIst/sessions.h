#ifndef SESSIONS__H
#define SESSIONS__H

#include <stddef.h>

#include "datacenter.h"

/**
 * Runs the server: creates the registration FIFO, starts the host thread and
 * the worker threads, and serves clients until SIGINT or SIGTERM arrives.
 * Those two signals must be blocked in the calling thread (and so in every
 * thread of the process) before the Data Center is initialized.
 *
 * @param dc Data Center already configured.
 * @param register_path Path of the registration FIFO to create.
 * @param max_clients Maximum number of simultaneous sessions (= worker threads).
 *
 * @return 0 if the server ran and stopped normally.
 * @return 1 on error.
 */
int server_run(DataCenter *dc, const char *register_path, size_t max_clients);

#endif // SESSIONS__H
