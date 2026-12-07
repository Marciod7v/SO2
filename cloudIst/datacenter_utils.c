#include "datacenter_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <math.h>
#include <errno.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/stat.h>

VMType *VMType_exists(DataCenter *dc, const char *type_id) {
	for (size_t i = 0; i < dc->num_vm_types; i++) {
		if (strncmp(type_id, dc->vm_types[i].id, MAX_STRING_SIZE) == 0) {
			return &dc->vm_types[i];
		}
	}

	return NULL;
}

Reservation *find_reservation_by_id(DataCenter *dc, const char *reservation_id) {
	for (size_t i = 0; i < dc->num_reservations; i++) {
		if (strncmp(dc->reservations[i].id, reservation_id, MAX_STRING_SIZE) == 0)
			return &dc->reservations[i];
	}

	return NULL;
}

Reservation *find_reservation_by_serial(DataCenter *dc, unsigned long serial) {
	for (size_t i = 0; i < dc->num_reservations; i++) {
		if (dc->reservations[i].serial == serial)
			return &dc->reservations[i];
	}

	return NULL;
}

/*
 * The reservation id is used to build directory paths, so it can not have
 * characters that would take us out of /tmp/CloudIST.
 */
static int reservation_id_is_valid(const char *id) {
	if (id[0] == '\0' || strcmp(id, ".") == 0 || strcmp(id, "..") == 0)
		return 0;

	return strchr(id, '/') == NULL;
}

int reservation_validate(DataCenter *dc, Reservation *reservation) {
	if (!reservation_id_is_valid(reservation->id)) {
		fprintf(stderr, "Invalid reservation id.\n");
		return 1;
	}

	if (reservation->items_count == 0 || reservation->items_count > MAX_RESERVATIONS_ITEMS) {
		fprintf(stderr, "Invalid number of items in the reservation.\n");
		return 1;
	}

	Resources total_resources[dc->num_servers];
	size_t count_hosted_vms[dc->num_servers];

	for (size_t i = 0; i < dc->num_servers; i++) {
		total_resources[i] = dc->servers[i].total;
		count_hosted_vms[i] = 0;
	}

	size_t total_vms = 0;
	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		size_t amount = item->amount;

		if (amount == 0 || amount > MAX_RESERVATION_VMS - total_vms) {
			fprintf(stderr, "Reservation exceeds VM limit or has zero VMs.\n");
			return 1;
		}

		total_vms += amount;

		VMType *vm_type = VMType_exists(dc, item->vm_type_id);

		if (vm_type == NULL) {
			fprintf(stderr, "VM of type %s does not exist\n", item->vm_type_id);
			return 1;
		}

		if (item->server_id == 0 || item->server_id > dc->num_servers) {
			fprintf(stderr, "Invalid server in reservation.\n");
			return 1;
		}

		size_t server_idx = item->server_id - 1;

		for (size_t j = 0; j < amount; j++) {
			if (!resources_can_fit(total_resources[server_idx], vm_type->required)) {
				fprintf(stderr, "Server \"%zu\" does not have enough total resources.\n", item->server_id);
				return 1;
			}

			resources_sub(&total_resources[server_idx], vm_type->required);
			count_hosted_vms[server_idx]++;
		}

		// Attach vm_type to item for later use.
		item->vm_type = vm_type;
	}

	for (size_t i = 0; i < dc->num_servers; i++) {
		if (count_hosted_vms[i] > MAX_HOSTED_VMS) {
			fprintf(stderr, "Reservation exceeds VM limit\n");
			return 1;
		}
	}

	return 0;
}

/*
 * Places the VMs of the reservation on the servers. Lock held, and the
 * caller already checked that everything fits.
 */
static int reservation_apply(DataCenter *dc, Reservation *reservation) {
	size_t vm_count = 0;
	for (size_t i = 0; i < reservation->items_count; i++) {
		vm_count += reservation->items[i].amount;
	}

	VM *new_vms[MAX_RESERVATION_VMS];
	size_t allocated = 0;

	for (; allocated < vm_count; allocated++) {
		new_vms[allocated] = calloc(1, sizeof(VM));
		if (new_vms[allocated] == NULL) {
			fprintf(stderr, "Failed to allocate VM.\n");
			for (size_t i = 0; i < allocated; i++)
				free(new_vms[i]);
			return 1;
		}
	}

	vm_count = 0;
	reservation->num_vms = 0;

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		Server *server = &dc->servers[item->server_id - 1];

		for (size_t j = 0; j < item->amount; j++) {
			VM *new_vm = new_vms[vm_count++];

			// Id of the reservation (at most 39 chars) + "_" + at most 3 digits.
			snprintf(new_vm->id, MAX_VM_ID_STRING, "%s_%zu", reservation->id, reservation->num_vms + 1);

			new_vm->type = item->vm_type;
			new_vm->server = server;
			new_vm->state = VM_STATE_RESERVED;
			new_vm->client_id = reservation->client_id;

			resources_sub(&server->available, item->vm_type->required);

			server->hosted_vms[server->num_hosted_vms++] = new_vm;
			reservation->vms[reservation->num_vms++] = new_vm;
		}
	}

	reservation->running_vms = 0;
	reservation->state = RES_STATE_PENDING;

	return 0;
}

int reservation_try_apply(DataCenter *dc, Reservation *reservation) {
	if (find_reservation_by_id(dc, reservation->id) != NULL) {
		fprintf(stderr, "Reservation with id %s already exists.\n", reservation->id);
		return 2;
	}

	if (dc->num_reservations >= MAX_RESERVATIONS) {
		fprintf(stderr, "Too many reservations.\n");
		return 2;
	}

	Resources available_resources[dc->num_servers];
	size_t num_hosted_vms[dc->num_servers];

	for (size_t i = 0; i < dc->num_servers; i++) {
		available_resources[i] = dc->servers[i].available;
		num_hosted_vms[i] = dc->servers[i].num_hosted_vms;
	}

	for (size_t i = 0; i < reservation->items_count; i++) {
		ReservationItem *item = &reservation->items[i];
		size_t server_idx = item->server_id - 1;

		for (size_t j = 0; j < item->amount; j++) {
			if (num_hosted_vms[server_idx] >= MAX_HOSTED_VMS ||
			    !resources_can_fit(available_resources[server_idx], item->vm_type->required)) {
				return 1;
			}

			resources_sub(&available_resources[server_idx], item->vm_type->required);
			num_hosted_vms[server_idx]++;
		}
	}

	if (reservation_apply(dc, reservation) != 0)
		return 2;

	reservation->serial = dc->next_serial++;
	dc->reservations[dc->num_reservations++] = *reservation;

	return 0;
}

// Gives the resources of the VM back to its server, removes it from the
// server's list and frees it. The reservation is not touched. (lock held)
static void vm_free(VM *vm) {
	Server *server = vm->server;

	resources_add(&server->available, vm->type->required);

	for (size_t j = 0; j < server->num_hosted_vms; j++) {
		if (server->hosted_vms[j] == vm) {
			// Shift the remaining VMs one position to the left.
			memmove(&server->hosted_vms[j],
			        &server->hosted_vms[j + 1],
			        (server->num_hosted_vms - j - 1) * sizeof(VM *));

			server->num_hosted_vms--;
			break;
		}
	}

	free(vm);
}

// Removes the reservation from the list by shifting the remaining ones. (lock held)
static void reservation_remove(DataCenter *dc, Reservation *reservation) {
	size_t idx = (size_t)(reservation - dc->reservations);

	memmove(&dc->reservations[idx],
	        &dc->reservations[idx + 1],
	        (dc->num_reservations - idx - 1) * sizeof(Reservation));

	dc->num_reservations--;
}

// Writes "/tmp/CloudIST/<reservation>[/<vm>]" in buffer.
static int build_path(char *buffer, size_t size, const char *reservation_id, const char *vm_id) {
	int written;

	if (vm_id == NULL)
		written = snprintf(buffer, size, "%s/%s", CLOUDIST_ROOT, reservation_id);
	else
		written = snprintf(buffer, size, "%s/%s/%s", CLOUDIST_ROOT, reservation_id, vm_id);

	return written < 0 || (size_t)written >= size;
}

void vm_destroy(DataCenter *dc, pid_t term_vm) {
	pthread_mutex_lock(&dc->lock);

	for (size_t i = 0; i < dc->num_reservations; i++) {
		Reservation *reservation = &dc->reservations[i];

		for (size_t k = 0; k < reservation->num_vms; k++) {
			VM *vm = reservation->vms[k];

			if (vm == NULL || vm->pid != term_vm)
				continue;

			char path[MAX_PATH_SIZE];

			if (build_path(path, sizeof(path), reservation->id, vm->id) == 0)
				remove_dir_recursive(path);

			reservation->vms[k] = NULL;
			reservation->running_vms--;
			vm_free(vm);

			if (reservation->running_vms == 0) {
				if (build_path(path, sizeof(path), reservation->id, NULL) == 0)
					rmdir(path);

				reservation->state = RES_STATE_FINISHED;
				reservation_remove(dc, reservation);
			}

			pthread_cond_broadcast(&dc->vm_event);
			pthread_mutex_unlock(&dc->lock);
			return;
		}
	}

	pthread_mutex_unlock(&dc->lock);
}

void reservation_cancel(DataCenter *dc, Reservation *reservation) {
	for (size_t k = 0; k < reservation->num_vms; k++) {
		if (reservation->vms[k] != NULL) {
			vm_free(reservation->vms[k]);
			reservation->vms[k] = NULL;
		}
	}

	char path[MAX_PATH_SIZE];

	if (build_path(path, sizeof(path), reservation->id, NULL) == 0 && path_exists(path))
		remove_dir_recursive(path);

	reservation_remove(dc, reservation);
	pthread_cond_broadcast(&dc->vm_event);
}

void reservation_signal_vms(Reservation *reservation, int sig) {
	for (size_t k = 0; k < reservation->num_vms; k++) {
		VM *vm = reservation->vms[k];

		// pid <= 1 would mean "no process" or something we must never signal.
		if (vm == NULL || vm->state != VM_STATE_RUNNING || vm->pid <= 1)
			continue;

		// Negative pid = the whole process group of the VM.
		kill(-vm->pid, sig);
	}
}

size_t reservation_collect_pids(Reservation *reservation, pid_t *out, size_t max) {
	size_t count = 0;

	for (size_t k = 0; k < reservation->num_vms && count < max; k++) {
		VM *vm = reservation->vms[k];

		if (vm != NULL && vm->state == VM_STATE_RUNNING && vm->pid > 1)
			out[count++] = vm->pid;
	}

	return count;
}

void signal_groups(const pid_t *pids, size_t count, int sig) {
	for (size_t i = 0; i < count; i++)
		kill(-pids[i], sig);
}

int groups_alive(const pid_t *pids, size_t count) {
	for (size_t i = 0; i < count; i++) {
		// Signal 0 only checks if there is somebody to receive the signals.
		if (kill(-pids[i], 0) == 0)
			return 1;
	}

	return 0;
}

// Creates a directory, ignoring the case where it already exists.
static int make_dir(const char *path) {
	if (mkdir(path, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "Failed to create directory %s.\n", path);
		return 1;
	}

	return 0;
}

int vm_prepare_directory(const char *reservation_id, VM *vm, char *vm_dir, size_t size) {
	char res_dir[MAX_PATH_SIZE];
	char input_folder[MAX_PATH_SIZE];

	if (build_path(res_dir, sizeof(res_dir), reservation_id, NULL) != 0 ||
	    build_path(vm_dir, size, reservation_id, vm->id) != 0) {
		fprintf(stderr, "VM directory path too long for VM %s.\n", vm->id);
		return 1;
	}

	if (absolute_path(vm->type->input_folder, input_folder, MAX_PATH_SIZE) != 0) {
		fprintf(stderr, "Failure to retrieve input folder's absolute path\n");
		return 1;
	}

	// copy_dir_recursive only creates the last component, so the two parents
	// have to exist first.
	if (make_dir(CLOUDIST_ROOT) != 0 || make_dir(res_dir) != 0)
		return 1;

	// Replicates the whole input tree into the VM's own folder.
	if (copy_dir_recursive(input_folder, vm_dir) != 0) {
		fprintf(stderr, "Failed to replicate inputs for VM %s.\n", vm->id);
		return 1;
	}

	return 0;
}

// CPULIMIT = 100 * VM vCPUs * local cores selected for CloudIST
//            / (vCPUs per server * number of servers)
// May exceed 100; its maximum is 100 * local cores.
static long vm_cpu_limit(DataCenter *dc, VMType *type) {
	double limit = 100.0 * type->required.cpu * (double)dc->local_cores
	               / (dc->servers[0].total.cpu * (double)dc->num_servers);
	long max_limit = 100 * (long)dc->local_cores;
	long rounded = lround(limit);

	if (rounded < 1)
		return 1;

	if (rounded > max_limit)
		return max_limit;

	return rounded;
}

/*
 * Runs in the child after fork(). Never returns. Everything that needs
 * malloc & co. was already prepared by the parent.
 */
static void spawn_vm_child(VM *vm, const char *vm_dir, const char *exec_path, const char *cpu_limit_str) {
	// New process group: the server can signal the VM and all its descendants
	// (e.g. the workload that cpulimit launches) at once.
	setpgid(0, 0);

	// The server blocks some signals and ignores SIGPIPE. That is inherited
	// through fork/exec, so the VM must get the default behavior back.
	sigset_t empty;
	sigemptyset(&empty);
	sigprocmask(SIG_SETMASK, &empty, NULL);
	signal(SIGPIPE, SIG_DFL);

	// RAM
	struct rlimit mem_limit;
	rlim_t ram_bytes = (rlim_t)vm->type->required.ram * 1024 * 1024 * 1024;
	mem_limit.rlim_cur = ram_bytes;
	mem_limit.rlim_max = ram_bytes;
	if (setrlimit(RLIMIT_AS, &mem_limit) != 0) {
		perror("Failed to set RAM limit");
	}

	if (chdir(vm_dir) != 0) {
		perror("Failure to change directory to VM folder");
		_exit(1);
	}

	int null_fd = open("/dev/null", O_WRONLY);
	if (null_fd == -1) {
		fprintf(stderr, "Failure to open /dev/null\n");
		_exit(1);
	}

	if (dup2(null_fd, STDOUT_FILENO) == -1) {
		fprintf(stderr, "Failure to redirect child stdout to /dev/null\n");
		_exit(1);
	}
	close(null_fd);

	execlp("cpulimit",
	       "cpulimit",
	       "-q",                 // Mute messages like "process XXXX detected/dead!".
	       "-f",                 // Makes cpu limit run on the foreground.
	       "-l", cpu_limit_str,
	       "--",
	       exec_path,
	       NULL);
	// failed to exec
	fprintf(stderr, "Failed to exec for VM %s.\n", vm->id);
	_exit(1);
}

// Drops a VM that was never launched from its reservation. (lock held)
static void drop_unlaunched_vm(DataCenter *dc, Reservation *res, VM *vm) {
	for (size_t k = 0; k < res->num_vms; k++) {
		if (res->vms[k] != vm)
			continue;

		res->vms[k] = NULL;
		res->running_vms--;
		vm_free(vm);
		break;
	}

	if (res->running_vms == 0) {
		char path[MAX_PATH_SIZE];

		if (build_path(path, sizeof(path), res->id, NULL) == 0)
			remove_dir_recursive(path);

		reservation_remove(dc, res);
	}

	pthread_cond_broadcast(&dc->vm_event);
}

int spawn_all_vms(DataCenter *dc, Reservation *res, VM **vms, char (*vm_dirs)[MAX_PATH_SIZE], size_t count) {
	int failed = 0;

	for (size_t i = 0; i < count; i++) {
		VM *vm = vms[i];

		if (failed) {
			// Something went wrong before: the remaining VMs are not launched.
			// (res may disappear in the last call, so it is not used after it)
			if (res != NULL)
				drop_unlaunched_vm(dc, res, vm);
			continue;
		}

		char cpu_limit_str[32];
		char exec_path[MAX_PATH_SIZE];

		snprintf(cpu_limit_str, sizeof(cpu_limit_str), "%ld", vm_cpu_limit(dc, vm->type));

		if (absolute_path(vm->type->exec_path, exec_path, MAX_PATH_SIZE) != 0) {
			fprintf(stderr, "Failure to retrieve executable's absolute path\n");
			failed = 1;
			drop_unlaunched_vm(dc, res, vm);
			continue;
		}

		pid_t pid = fork();
		if (pid < 0) {
			fprintf(stderr, "Failed to fork for VM %s.\n", vm->id);
			failed = 1;
			drop_unlaunched_vm(dc, res, vm);
		} else if (pid == 0) {
			spawn_vm_child(vm, vm_dirs[i], exec_path, cpu_limit_str); // does not return
		} else {
			// Also done by the child: whoever runs first wins, so that the
			// group exists when we send the first signal.
			setpgid(pid, pid);
			vm->pid = pid;
			vm->state = VM_STATE_RUNNING;
		}
	}

	return failed;
}
