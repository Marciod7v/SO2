#include "datacenter.h"
#include "datacenter_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <unistd.h>

// Pause of the waiter thread when there is no child process to wait for.
#define WAITER_IDLE_NSEC 50000000L

// Adds seconds to a time point.
static void add_seconds(struct timespec *ts, time_t seconds) {
  ts->tv_sec += seconds;
}

// Pause between checks of the process groups while we wait for them to end.
#define GROUP_CHECK_MSEC 50

// Time point "now + msec".
static struct timespec after_msec(long msec) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  ts.tv_sec += msec / 1000;
  ts.tv_nsec += (msec % 1000) * 1000000L;

  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000L;
  }

  return ts;
}

static int time_passed(const struct timespec *deadline) {
  struct timespec now;

  clock_gettime(CLOCK_MONOTONIC, &now);

  return now.tv_sec > deadline->tv_sec ||
         (now.tv_sec == deadline->tv_sec && now.tv_nsec >= deadline->tv_nsec);
}

// Most processes we keep track of when a reservation is stopped (VMs and their descendants).
#define MAX_TRACKED_PROCESSES 1024

/*
 * Waits (lock held) until none of the processes is running or the deadline
 * passes. Returns 1 if there are still processes running.
 *
 * The VM may have launched other processes that outlive it, so the
 * processes must be checked directly and not only the reservation.
 */
static int wait_processes_end(DataCenter *dc, const pid_t *pids, size_t count, const struct timespec *deadline) {
  while (dc->running && processes_alive(pids, count) && !time_passed(deadline)) {
    struct timespec tick = after_msec(GROUP_CHECK_MSEC);
    pthread_cond_timedwait(&dc->vm_event, &dc->lock, &tick);
  }

  return processes_alive(pids, count);
}

/*
 * Thread that collects the VMs (child processes) that end, one by one, and
 * releases their resources.
 */
static void *datacenter_vm_wait_thread(void *arg) {
  DataCenter *dc = (DataCenter *)arg;

  while (1) {
    int wstatus = 0;
    pid_t term_pid = waitpid(-1, &wstatus, 0);

    if (term_pid > 0) {
      vm_destroy(dc, term_pid);
      continue;
    }

    if (errno == EINTR)
      continue;

    if (errno == ECHILD) {
      // No child to wait for. Stop if the Data Center is shutting down.
      pthread_mutex_lock(&dc->lock);
      int should_stop = !dc->running;
      pthread_mutex_unlock(&dc->lock);

      if (should_stop)
        break;

      struct timespec idle = {0, WAITER_IDLE_NSEC};
      nanosleep(&idle, NULL);
    } else {
      perror("Failed to wait for VM");
      break;
    }
  }

  return NULL;
}

int datacenter_init(DataCenter *dc) {
  dc->servers = NULL;
  dc->num_servers = 0;
  dc->num_vm_types = 0;
  dc->num_reservations = 0;
  dc->next_serial = 1;
  dc->active_timers = 0;
  dc->local_cores = 1;

  int err = pthread_mutex_init(&dc->lock, NULL);
  if (err != 0) {
    fprintf(stderr, "Failed to initialize Data Center mutex: %s\n", strerror(err));
    return 1;
  }

  // The timeouts are measured with the monotonic clock, so changes of the
  // system time do not affect them.
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
  err = pthread_cond_init(&dc->vm_event, &attr);
  pthread_condattr_destroy(&attr);

  if (err != 0) {
    fprintf(stderr, "Failed to initialize Data Center condition: %s\n", strerror(err));
    pthread_mutex_destroy(&dc->lock);
    return 1;
  }

  dc->running = 1;
  err = pthread_create(&dc->waiter_tid, NULL, datacenter_vm_wait_thread, (void *)dc);
  if (err != 0) {
    fprintf(stderr, "Failed to create VM waiting thread: %s\n", strerror(err));
    pthread_cond_destroy(&dc->vm_event);
    pthread_mutex_destroy(&dc->lock);
    return 1;
  }

  return 0;
}

// Waits (lock held) until there are no reservations or the time is over.
// Returns 1 if there are still reservations.
static int wait_no_reservations(DataCenter *dc, const struct timespec *deadline) {
  while (dc->num_reservations > 0) {
    if (pthread_cond_timedwait(&dc->vm_event, &dc->lock, deadline) == ETIMEDOUT)
      break;
  }

  return dc->num_reservations > 0;
}

void datacenter_stop(DataCenter *dc) {
  pthread_mutex_lock(&dc->lock);

  dc->running = 0;
  // Wakes up the timeout threads and whoever waits for resources.
  pthread_cond_broadcast(&dc->vm_event);

  pthread_mutex_unlock(&dc->lock);
}

void datacenter_destroy(DataCenter *dc) {
  datacenter_stop(dc);

  pthread_mutex_lock(&dc->lock);

  // The VMs that are still running are asked to stop (SIGTERM) and, if
  // their processes are still there after the grace period, killed (SIGKILL).
  size_t max_roots = dc->num_reservations * MAX_RESERVATION_VMS;
  pid_t *roots = malloc((max_roots > 0 ? max_roots : 1) * sizeof(pid_t));
  pid_t *procs = malloc(MAX_TRACKED_PROCESSES * sizeof(pid_t));

  if (roots != NULL && procs != NULL) {
    size_t nroots = 0;

    for (size_t i = 0; i < dc->num_reservations; i++)
      nroots += reservation_collect_pids(&dc->reservations[i], roots + nroots, max_roots - nroots);

    // The list of processes is made before the first signal (see collect_processes).
    size_t count = collect_processes(roots, nroots, procs, MAX_TRACKED_PROCESSES);

    signal_groups(roots, nroots, SIGTERM);
    signal_processes(procs, count, SIGTERM);

    struct timespec grace;
    clock_gettime(CLOCK_MONOTONIC, &grace);
    add_seconds(&grace, KILL_GRACE_SECONDS);

    // dc->running is already 0 here, so wait_processes_end can not be used.
    while (processes_alive(procs, count) && !time_passed(&grace)) {
      struct timespec tick = after_msec(GROUP_CHECK_MSEC);
      pthread_cond_timedwait(&dc->vm_event, &dc->lock, &tick);
    }

    if (processes_alive(procs, count)) {
      signal_groups(roots, nroots, SIGKILL);
      signal_processes(procs, count, SIGKILL);
    }
  }

  free(roots);
  free(procs);

  // Wait for the waiter thread to collect the VMs. Reservations whose VMs
  // were never launched have nobody to end them, so this is limited in time.
  struct timespec deadline = after_msec(KILL_GRACE_SECONDS * 1000L);
  wait_no_reservations(dc, &deadline);

  // The timeout threads use dc, so they must be gone before it is destroyed.
  while (dc->active_timers > 0)
    pthread_cond_wait(&dc->vm_event, &dc->lock);

  pthread_mutex_unlock(&dc->lock);

  pthread_join(dc->waiter_tid, NULL);

  for (size_t i = 0; i < dc->num_servers; i++) {
    for (size_t j = 0; j < dc->servers[i].num_hosted_vms; j++) {
      free(dc->servers[i].hosted_vms[j]);
    }
  }
  free(dc->servers);
  pthread_cond_destroy(&dc->vm_event);
  pthread_mutex_destroy(&dc->lock);
}

int datacenter_configure(DataCenter *dc, size_t num_servers, Resources *resources, size_t local_cores) {
  if (num_servers == 0 || local_cores == 0 || resources->ram == 0 || resources->disk == 0 || resources->cpu <= 0.0) {
    fprintf(stderr, "Invalid configuration values.\n");
    return 1;
  }

  dc->servers = calloc(num_servers, sizeof(Server));

  if (dc->servers == NULL) {
    fprintf(stderr, "Failed to allocate memory for servers.\n");
    return 1;
  }

  for (size_t i = 0; i < num_servers; i++) {
    dc->servers[i].id = i + 1;
    dc->servers[i].total = *resources;
    dc->servers[i].available = *resources;
    dc->servers[i].num_hosted_vms = 0;
  }

  dc->num_servers = num_servers;
  dc->local_cores = local_cores;

  return 0;
}

int datacenter_define_VM(DataCenter *dc, VMType *type) {
  if (!file_exists(type->exec_path)) {
    fprintf(stderr, "Invalid executable path %s.\n", type->exec_path);
    return 1;
  }

  if (!path_exists(type->input_folder)) {
    fprintf(stderr, "Invalid input folder %s.\n", type->input_folder);
    return 1;
  }

  pthread_mutex_lock(&dc->lock);

  if (VMType_exists(dc, type->id) != NULL) {
    pthread_mutex_unlock(&dc->lock);
    fprintf(stderr, "VM type with id %s already exists.\n", type->id);
    return 1;
  }

  if (dc->num_vm_types >= MAX_VM_TYPES) {
    pthread_mutex_unlock(&dc->lock);
    fprintf(stderr, "Maximum of VM types reached.\n");
    return 1;
  }

  dc->vm_types[dc->num_vm_types++] = *type;

  pthread_mutex_unlock(&dc->lock);

  return 0;
}

int datacenter_reserve(DataCenter *dc, Reservation *reservation) {
  int result = 1;

  pthread_mutex_lock(&dc->lock);

  if (reservation_validate(dc, reservation) != 0) {
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  while (dc->running) {
    int status = reservation_try_apply(dc, reservation);

    if (status == 0) {
      result = 0;
      break;
    }

    if (status == 2) // failure, don't try again
      break;

    // status == 1: resources in use. Sleep until a VM ends (the broadcast
    // is done by vm_destroy). The timeout only avoids waiting forever if the
    // server is shutting down.
    fprintf(stderr, "Not enough current capacity. Waiting...\n");

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    add_seconds(&deadline, 1);
    pthread_cond_timedwait(&dc->vm_event, &dc->lock, &deadline);
  }

  pthread_mutex_unlock(&dc->lock);

  return result;
}

typedef struct TimeoutArg {
  DataCenter *dc;
  unsigned long serial;
  unsigned int timeout;
} TimeoutArg;

/*
 * Thread of a reservation with timeout. Sleeps until the reservation ends or
 * the time runs out. In the second case: SIGTERM to the VMs, SIGKILL if they
 * are still alive after the grace period and, in the end, SIGUSR1 to the
 * client.
 */
static void *datacenter_timeout_thread(void *arg) {
  TimeoutArg targ = *(TimeoutArg *)arg;
  DataCenter *dc = targ.dc;
  free(arg);

  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  add_seconds(&deadline, (time_t)targ.timeout);

  pid_t client_pid = 0;
  int expired = 0;

  pthread_mutex_lock(&dc->lock);

  // 1. Wait for the end of the reservation or for the timeout.
  Reservation *res;
  while (dc->running && (res = find_reservation_by_serial(dc, targ.serial)) != NULL) {
    client_pid = res->client_pid;

    if (pthread_cond_timedwait(&dc->vm_event, &dc->lock, &deadline) == ETIMEDOUT) {
      expired = 1;
      break;
    }
  }

  res = find_reservation_by_serial(dc, targ.serial);

  if (expired && dc->running && res != NULL) {
    pid_t roots[MAX_RESERVATION_VMS];
    pid_t procs[MAX_TRACKED_PROCESSES];
    size_t nroots = reservation_collect_pids(res, roots, MAX_RESERVATION_VMS);

    // The list of processes is made before the first signal (see collect_processes).
    size_t count = collect_processes(roots, nroots, procs, MAX_TRACKED_PROCESSES);

    client_pid = res->client_pid;
    signal_groups(roots, nroots, SIGTERM);
    signal_processes(procs, count, SIGTERM);

    // 2. Grace period: the processes may take up to KILL_GRACE_SECONDS to end.
    deadline = after_msec(KILL_GRACE_SECONDS * 1000L);

    if (wait_processes_end(dc, procs, count, &deadline)) {
      // 3. They did not end: SIGKILL.
      signal_groups(roots, nroots, SIGKILL);
      signal_processes(procs, count, SIGKILL);
    }

    // Wait until the waiter thread collects the VMs (the reservation ends).
    while (dc->running && (res = find_reservation_by_serial(dc, targ.serial)) != NULL) {
      client_pid = res->client_pid;
      pthread_cond_wait(&dc->vm_event, &dc->lock);
    }
  } else {
    expired = 0;
  }

  if (!dc->running)
    expired = 0;

  pthread_mutex_unlock(&dc->lock);

  // 4. Tells the client what happened (if it is still connected).
  if (expired && client_pid > 1)
    kill(client_pid, SIGUSR1);

  pthread_mutex_lock(&dc->lock);
  dc->active_timers--;
  pthread_cond_broadcast(&dc->vm_event);
  pthread_mutex_unlock(&dc->lock);

  return NULL;
}

// Starts the timeout thread of a reservation. (lock held)
static void start_timeout_thread(DataCenter *dc, unsigned long serial, unsigned int timeout) {
  TimeoutArg *arg = malloc(sizeof(TimeoutArg));

  if (arg == NULL) {
    fprintf(stderr, "Failed to start the timeout of the reservation.\n");
    return;
  }

  arg->dc = dc;
  arg->serial = serial;
  arg->timeout = timeout;

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

  dc->active_timers++;

  pthread_t tid;
  int err = pthread_create(&tid, &attr, datacenter_timeout_thread, arg);
  pthread_attr_destroy(&attr);

  if (err != 0) {
    fprintf(stderr, "Failed to create timeout thread: %s\n", strerror(err));
    dc->active_timers--;
    free(arg);
  }
}

int datacenter_execute(DataCenter *dc, const char *reservation_id) {
  VM *vms[MAX_RESERVATION_VMS];
  char vm_dirs[MAX_RESERVATION_VMS][MAX_PATH_SIZE];
  char res_id[MAX_STRING_SIZE];
  size_t count = 0;
  unsigned long serial;
  unsigned int timeout;

  // 1. Takes the reservation: from now on nobody else can execute it.
  pthread_mutex_lock(&dc->lock);

  Reservation *res = find_reservation_by_id(dc, reservation_id);

  if (res == NULL) {
    fprintf(stderr, "Reservation ID %s not found.\n", reservation_id);
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  if (res->state != RES_STATE_PENDING) {
    fprintf(stderr, "Reservation ID %s is not in a pending state.\n", reservation_id);
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  res->state = RES_STATE_RUNNING;
  // Must be set before the VMs are launched, otherwise it would race with the waiting thread.
  res->running_vms = res->num_vms;

  serial = res->serial;
  timeout = res->timeout;
  snprintf(res_id, sizeof(res_id), "%s", res->id);

  for (size_t k = 0; k < res->num_vms; k++)
    vms[count++] = res->vms[k];

  pthread_mutex_unlock(&dc->lock);

  // 2. Prepares the directory of each VM. It is slow (copies files), so it is
  // done without the lock. The VMs can not disappear meanwhile: they have no
  // pid yet, so nobody else can free them.
  int failed = 0;
  for (size_t i = 0; i < count && !failed; i++) {
    if (vm_prepare_directory(res_id, vms[i], vm_dirs[i], MAX_PATH_SIZE) != 0)
      failed = 1;
  }

  pthread_mutex_lock(&dc->lock);

  res = find_reservation_by_serial(dc, serial);

  if (res == NULL) { // should never happen
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  if (failed) {
    reservation_cancel(dc, res);
    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  // 3. Launches the processes. Done with the lock, so that the waiter can not
  // see the end of a VM whose pid was not recorded yet.
  if (spawn_all_vms(dc, res, vms, vm_dirs, count) != 0) {
    // The VMs that were already launched are stopped.
    res = find_reservation_by_serial(dc, serial);
    if (res != NULL)
      reservation_signal_vms(res, SIGKILL);

    pthread_mutex_unlock(&dc->lock);
    return 1;
  }

  if (timeout > 0)
    start_timeout_thread(dc, serial, timeout);

  pthread_mutex_unlock(&dc->lock);

  return 0;
}

int datacenter_list_vms(DataCenter *dc, VMInfo **infos, size_t *count) {
  *infos = NULL;
  *count = 0;

  pthread_mutex_lock(&dc->lock);

  size_t total = 0;
  for (size_t i = 0; i < dc->num_servers; i++)
    total += dc->servers[i].num_hosted_vms;

  if (total > 0) {
    *infos = calloc(total, sizeof(VMInfo));

    if (*infos == NULL) {
      pthread_mutex_unlock(&dc->lock);
      return 1;
    }
  }

  for (size_t i = 0; i < dc->num_servers; i++) {
    Server *server = &dc->servers[i];

    for (size_t j = 0; j < server->num_hosted_vms; j++) {
      VM *vm = server->hosted_vms[j];
      VMInfo *info = &(*infos)[(*count)++];

      snprintf(info->vm_id, sizeof(info->vm_id), "%s", vm->id);
      snprintf(info->vm_type_id, sizeof(info->vm_type_id), "%s", vm->type->id);
      info->client_id = vm->client_id;
      info->server_id = server->id;
      info->state = (char)vm->state;
    }
  }

  pthread_mutex_unlock(&dc->lock);

  return 0;
}

void datacenter_end_session(DataCenter *dc, int client_id) {
  pthread_mutex_lock(&dc->lock);

  // Backwards, because removing a reservation shifts the ones after it.
  size_t i = dc->num_reservations;
  while (i > 0) {
    i--;
    Reservation *res = &dc->reservations[i];

    if (res->client_id != client_id)
      continue;

    if (res->state == RES_STATE_PENDING)
      reservation_cancel(dc, res);
    else
      res->client_pid = 0; // keeps running, but there is no client to notify
  }

  pthread_mutex_unlock(&dc->lock);
}
