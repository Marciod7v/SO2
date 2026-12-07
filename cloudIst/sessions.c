#include "sessions.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

// How often (ms) blocked threads wake up to check if the server is stopping.
#define POLL_TICK_MS 200

// How long (ms) a worker waits for the client to open its response pipe.
#define OPEN_TIMEOUT_MS 5000

// A request to start a session, as received through the registration FIFO.
typedef struct ConnectRequest {
  char req_pipe[MAX_PIPE_PATH_LENGTH];
  char resp_pipe[MAX_PIPE_PATH_LENGTH];
  unsigned int client_id;
  int client_pid;
} ConnectRequest;

/*
 * Everything shared by the host thread and the workers. The buffer is a ring
 * (producer-consumer): the host produces requests, the workers consume them.
 */
typedef struct ServerContext {
  DataCenter *dc;
  int register_fd;

  ConnectRequest *buffer;
  size_t capacity;
  size_t head;   // next position to consume
  size_t count;  // requests waiting in the buffer
  pthread_mutex_t lock;
  pthread_cond_t not_empty;  // the buffer has at least one request
  pthread_cond_t not_full;   // the buffer has room for one more request

  atomic_int stop;
} ServerContext;

/* ------------------------------------------------------------------ */
/* Buffer                                                             */
/* ------------------------------------------------------------------ */

// Returns 0 if the request was stored, 1 if the server is stopping.
static int buffer_put(ServerContext *ctx, const ConnectRequest *request) {
  pthread_mutex_lock(&ctx->lock);

  while (ctx->count == ctx->capacity && !atomic_load(&ctx->stop))
    pthread_cond_wait(&ctx->not_full, &ctx->lock);

  if (atomic_load(&ctx->stop)) {
    pthread_mutex_unlock(&ctx->lock);
    return 1;
  }

  ctx->buffer[(ctx->head + ctx->count) % ctx->capacity] = *request;
  ctx->count++;

  pthread_cond_signal(&ctx->not_empty);
  pthread_mutex_unlock(&ctx->lock);

  return 0;
}

// Returns 0 if a request was taken, 1 if the server is stopping.
static int buffer_get(ServerContext *ctx, ConnectRequest *request) {
  pthread_mutex_lock(&ctx->lock);

  while (ctx->count == 0 && !atomic_load(&ctx->stop))
    pthread_cond_wait(&ctx->not_empty, &ctx->lock);

  if (atomic_load(&ctx->stop)) {
    pthread_mutex_unlock(&ctx->lock);
    return 1;
  }

  *request = ctx->buffer[ctx->head];
  ctx->head = (ctx->head + 1) % ctx->capacity;
  ctx->count--;

  pthread_cond_signal(&ctx->not_full);
  pthread_mutex_unlock(&ctx->lock);

  return 0;
}

/* ------------------------------------------------------------------ */
/* Host thread                                                        */
/* ------------------------------------------------------------------ */

static void *host_thread(void *arg) {
  ServerContext *ctx = (ServerContext *)arg;

  while (!atomic_load(&ctx->stop)) {
    struct pollfd pfd = {.fd = ctx->register_fd, .events = POLLIN, .revents = 0};
    int ready = poll(&pfd, 1, POLL_TICK_MS);

    if (ready <= 0) // timeout (to check ctx->stop) or EINTR
      continue;

    unsigned char opcode;
    if (read_all(ctx->register_fd, &opcode, 1) != 1)
      continue;

    if (opcode != CONNECT) // not a session request: ignored
      continue;

    unsigned char msg[SIZE_CONNECT_REQ - 1];
    if (read_all(ctx->register_fd, msg, sizeof(msg)) != 1)
      continue;

    const unsigned char *cursor = msg;
    ConnectRequest request;

    unpack_string(&cursor, request.req_pipe, MAX_PIPE_PATH_LENGTH);
    unpack_string(&cursor, request.resp_pipe, MAX_PIPE_PATH_LENGTH);
    unpack_bytes(&cursor, &request.client_id, sizeof(request.client_id));
    unpack_bytes(&cursor, &request.client_pid, sizeof(request.client_pid));

    // Blocks here while all the workers are busy and the buffer is full.
    if (buffer_put(ctx, &request) != 0)
      break;
  }

  return NULL;
}

/* ------------------------------------------------------------------ */
/* Sessions                                                           */
/* ------------------------------------------------------------------ */

typedef struct Session {
  DataCenter *dc;
  int client_id;
  pid_t client_pid;
  int req_fd;
  int resp_fd;
  int has_reservation;                 // only one reservation per session
  char reservation_id[MAX_STRING_SIZE];
} Session;

static int send_result(Session *s, char result) {
  return write_all(s->resp_fd, &result, 1) == 1 ? 0 : 1;
}

static int handle_define(Session *s) {
  unsigned char msg[MAX_STRING_SIZE + 2 * MAX_PATH_SIZE + 2 * sizeof(size_t) + sizeof(double)];

  if (read_all(s->req_fd, msg, sizeof(msg)) != 1)
    return 1;

  const unsigned char *cursor = msg;
  VMType type;
  memset(&type, 0, sizeof(type));

  unpack_string(&cursor, type.id, MAX_STRING_SIZE);
  unpack_string(&cursor, type.input_folder, MAX_PATH_SIZE);
  unpack_string(&cursor, type.exec_path, MAX_PATH_SIZE);
  unpack_bytes(&cursor, &type.required.ram, sizeof(size_t));
  unpack_bytes(&cursor, &type.required.disk, sizeof(size_t));
  unpack_bytes(&cursor, &type.required.cpu, sizeof(double));

  return send_result(s, datacenter_define_VM(s->dc, &type) == 0 ? 0 : 1);
}

static int handle_reserve(Session *s) {
  unsigned char header[MAX_STRING_SIZE + sizeof(unsigned int) + sizeof(size_t)];

  if (read_all(s->req_fd, header, sizeof(header)) != 1)
    return 1;

  const unsigned char *cursor = header;
  Reservation reservation;
  memset(&reservation, 0, sizeof(reservation));

  size_t items_count;

  unpack_string(&cursor, reservation.id, MAX_STRING_SIZE);
  unpack_bytes(&cursor, &reservation.timeout, sizeof(unsigned int));
  unpack_bytes(&cursor, &items_count, sizeof(size_t));

  // Clients follow the protocol, so this never happens. If it does, we can
  // not know where the next message starts: the session is closed.
  if (items_count > MAX_RESERVATIONS_ITEMS)
    return 1;

  size_t item_size = MAX_STRING_SIZE + 2 * sizeof(size_t);
  unsigned char items[MAX_RESERVATIONS_ITEMS * (MAX_STRING_SIZE + 2 * sizeof(size_t))];

  if (items_count > 0 && read_all(s->req_fd, items, items_count * item_size) != 1)
    return 1;

  cursor = items;
  for (size_t i = 0; i < items_count; i++) {
    ReservationItem *item = &reservation.items[i];

    unpack_string(&cursor, item->vm_type_id, MAX_STRING_SIZE);
    unpack_bytes(&cursor, &item->amount, sizeof(size_t));
    unpack_bytes(&cursor, &item->server_id, sizeof(size_t));
  }
  reservation.items_count = items_count;

  if (s->has_reservation) {
    fprintf(stderr, "Client %d already has a reservation.\n", s->client_id);
    return send_result(s, 1);
  }

  reservation.client_id = s->client_id;
  reservation.client_pid = s->client_pid;

  if (datacenter_reserve(s->dc, &reservation) != 0)
    return send_result(s, 1);

  s->has_reservation = 1;
  snprintf(s->reservation_id, sizeof(s->reservation_id), "%s", reservation.id);

  return send_result(s, 0);
}

static int handle_run(Session *s) {
  unsigned char msg[MAX_STRING_SIZE];

  if (read_all(s->req_fd, msg, sizeof(msg)) != 1)
    return 1;

  const unsigned char *cursor = msg;
  char id[MAX_STRING_SIZE];

  unpack_string(&cursor, id, MAX_STRING_SIZE);

  // A client can only execute its own reservation.
  if (!s->has_reservation || strncmp(id, s->reservation_id, MAX_STRING_SIZE) != 0) {
    fprintf(stderr, "Client %d does not have a reservation with id %s.\n", s->client_id, id);
    return send_result(s, 1);
  }

  return send_result(s, datacenter_execute(s->dc, id) == 0 ? 0 : 1);
}

static int handle_list(Session *s) {
  VMInfo *infos;
  size_t count;

  if (datacenter_list_vms(s->dc, &infos, &count) != 0)
    return send_result(s, 1);

  size_t size = 1 + sizeof(size_t) + count * SIZE_VM_INFO;
  unsigned char *msg = malloc(size);

  if (msg == NULL) {
    free(infos);
    return send_result(s, 1);
  }

  unsigned char *cursor = msg;
  char result = 0;

  pack_bytes(&cursor, &result, 1);
  pack_bytes(&cursor, &count, sizeof(size_t));

  for (size_t i = 0; i < count; i++) {
    pack_string(&cursor, infos[i].vm_id, MAX_VM_ID_STRING);
    pack_string(&cursor, infos[i].vm_type_id, MAX_STRING_SIZE);
    pack_bytes(&cursor, &infos[i].client_id, sizeof(int));
    pack_bytes(&cursor, &infos[i].server_id, sizeof(size_t));
    pack_bytes(&cursor, &infos[i].state, 1);
  }

  int err = write_all(s->resp_fd, msg, size) == 1 ? 0 : 1;

  free(msg);
  free(infos);

  return err;
}

// Removes O_NONBLOCK from a file descriptor.
static int set_blocking(int fd) {
  int flags = fcntl(fd, F_GETFL);

  if (flags == -1)
    return 1;

  return fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) == -1 ? 1 : 0;
}

/*
 * Opens the client's pipes. The client already created them before asking for
 * the session. Opening the request pipe for reading does not wait for the
 * client (O_NONBLOCK), but opening the response pipe for writing fails with
 * ENXIO until the client opens it for reading, so we try again for a while.
 */
static int open_pipes(ServerContext *ctx, const ConnectRequest *request, Session *s) {
  s->req_fd = open(request->req_pipe, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (s->req_fd == -1) {
    fprintf(stderr, "Failed to open request pipe %s: %s\n", request->req_pipe, strerror(errno));
    return 1;
  }

  s->resp_fd = -1;
  for (int waited = 0; waited < OPEN_TIMEOUT_MS && !atomic_load(&ctx->stop); waited += 10) {
    s->resp_fd = open(request->resp_pipe, O_WRONLY | O_NONBLOCK | O_CLOEXEC);

    if (s->resp_fd != -1 || errno != ENXIO)
      break;

    struct timespec pause = {0, 10 * 1000000L};
    nanosleep(&pause, NULL);
  }

  if (s->resp_fd == -1) {
    fprintf(stderr, "Failed to open response pipe %s\n", request->resp_pipe);
    close(s->req_fd);
    return 1;
  }

  if (set_blocking(s->req_fd) != 0 || set_blocking(s->resp_fd) != 0) {
    close(s->req_fd);
    close(s->resp_fd);
    return 1;
  }

  return 0;
}

// Answers the connect request with the specifications of the Data Center.
static int send_connect_response(Session *s) {
  unsigned char msg[SIZE_CONNECT_RESP];
  unsigned char *cursor = msg;
  char result = 0;

  // servers and total are read-only after the configuration: no lock needed.
  size_t num_servers = s->dc->num_servers;
  Resources total = s->dc->servers[0].total;

  pack_bytes(&cursor, &result, 1);
  pack_bytes(&cursor, &num_servers, sizeof(size_t));
  pack_bytes(&cursor, &total.ram, sizeof(size_t));
  pack_bytes(&cursor, &total.disk, sizeof(size_t));
  pack_bytes(&cursor, &total.cpu, sizeof(double));

  return write_all(s->resp_fd, msg, sizeof(msg)) == 1 ? 0 : 1;
}

static void run_session(ServerContext *ctx, const ConnectRequest *request) {
  Session s;
  memset(&s, 0, sizeof(s));

  s.dc = ctx->dc;
  s.client_id = (int)request->client_id;
  s.client_pid = request->client_pid;

  if (open_pipes(ctx, request, &s) != 0)
    return;

  if (send_connect_response(&s) == 0) {
    int active = 1;

    while (active && !atomic_load(&ctx->stop)) {
      struct pollfd pfd = {.fd = s.req_fd, .events = POLLIN, .revents = 0};
      int ready = poll(&pfd, 1, POLL_TICK_MS);

      if (ready < 0) {
        if (errno == EINTR)
          continue;
        break;
      }

      if (ready == 0)
        continue;

      unsigned char opcode;

      // 0 = end of file: the client closed its pipes (or died).
      if (read_all(s.req_fd, &opcode, 1) != 1)
        break;

      switch (opcode) {
        case DEFINE:     active = handle_define(&s) == 0;  break;
        case RESERVE:    active = handle_reserve(&s) == 0; break;
        case EXE:        active = handle_run(&s) == 0;     break;
        case LIST:       active = handle_list(&s) == 0;    break;
        case DISCONNECT: active = 0;                       break;
        default:         active = 0;                       break; // unknown: protocol broken
      }
    }
  }

  // Whatever the reason the session ended: forget the client. Reservations
  // that are running are kept.
  datacenter_end_session(ctx->dc, s.client_id);

  close(s.req_fd);
  close(s.resp_fd);
}

static void *worker_thread(void *arg) {
  ServerContext *ctx = (ServerContext *)arg;
  ConnectRequest request;

  while (buffer_get(ctx, &request) == 0)
    run_session(ctx, &request);

  return NULL;
}

/* ------------------------------------------------------------------ */
/* Server                                                             */
/* ------------------------------------------------------------------ */

int server_run(DataCenter *dc, const char *register_path, size_t max_clients) {
  ServerContext ctx;
  memset(&ctx, 0, sizeof(ctx));

  ctx.dc = dc;
  ctx.capacity = max_clients;
  atomic_init(&ctx.stop, 0);

  // A client that dies must not kill the server when we write to its pipe.
  signal(SIGPIPE, SIG_IGN);

  unlink(register_path);
  if (mkfifo(register_path, 0666) != 0) {
    fprintf(stderr, "Failed to create the FIFO %s: %s\n", register_path, strerror(errno));
    return 1;
  }

  // O_RDWR: the server is also a writer of its own FIFO, so reading never
  // returns end of file when the clients leave.
  ctx.register_fd = open(register_path, O_RDWR | O_CLOEXEC);
  if (ctx.register_fd == -1) {
    fprintf(stderr, "Failed to open the FIFO %s: %s\n", register_path, strerror(errno));
    unlink(register_path);
    return 1;
  }

  ctx.buffer = calloc(max_clients, sizeof(ConnectRequest));
  pthread_t *workers = calloc(max_clients, sizeof(pthread_t));

  if (ctx.buffer == NULL || workers == NULL) {
    fprintf(stderr, "Out of memory.\n");
    free(ctx.buffer);
    free(workers);
    close(ctx.register_fd);
    unlink(register_path);
    return 1;
  }

  pthread_mutex_init(&ctx.lock, NULL);
  pthread_cond_init(&ctx.not_empty, NULL);
  pthread_cond_init(&ctx.not_full, NULL);

  int result = 0;
  size_t started = 0;

  for (; started < max_clients; started++) {
    if (pthread_create(&workers[started], NULL, worker_thread, &ctx) != 0) {
      fprintf(stderr, "Failed to create worker thread.\n");
      result = 1;
      break;
    }
  }

  pthread_t host;
  int host_started = 0;

  if (result == 0) {
    if (pthread_create(&host, NULL, host_thread, &ctx) != 0) {
      fprintf(stderr, "Failed to create host thread.\n");
      result = 1;
    } else {
      host_started = 1;
    }
  }

  if (result == 0) {
    // Wait here (in the main thread) for the signal that stops the server.
    sigset_t set;
    int sig;

    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigwait(&set, &sig);
  }

  // Shutdown: tell everybody to stop, wake the ones that are sleeping.
  pthread_mutex_lock(&ctx.lock);
  atomic_store(&ctx.stop, 1);
  pthread_cond_broadcast(&ctx.not_empty);
  pthread_cond_broadcast(&ctx.not_full);
  pthread_mutex_unlock(&ctx.lock);

  // Workers waiting for resources inside the Data Center must give up too.
  datacenter_stop(dc);

  if (host_started)
    pthread_join(host, NULL);

  for (size_t i = 0; i < started; i++)
    pthread_join(workers[i], NULL);

  pthread_cond_destroy(&ctx.not_empty);
  pthread_cond_destroy(&ctx.not_full);
  pthread_mutex_destroy(&ctx.lock);

  close(ctx.register_fd);
  unlink(register_path);

  free(ctx.buffer);
  free(workers);

  return result;
}
