#ifndef DATACENTER_UTILS__H
#define DATACENTER_UTILS__H

#include "datacenter.h"

/*
 * Every function below that says "lock held" must be called with dc->lock
 * locked by the caller. The others lock it by themselves.
 */

/**
 * Checks if a VMType with the given id exists. (lock held)
 *
 * @param dc Pointer to Data Center.
 * @param type_id Id of VM type being checked.
 *
 * @return Pointer to VMType if it exists.
 * @return NULL if VMType does not exist.
 */
VMType *VMType_exists(DataCenter *dc, const char *type_id);

/**
 * Checks that the reservation is well formed and that it could fit in the
 * servers if they were empty. The Data Center state is left unchanged.
 * Also fills in the vm_type pointer of each item. (lock held)
 *
 * @param dc Data Center where the reservation will be validated.
 * @param reservation Reservation to validate.
 *
 * @return 0 if the reservation is valid.
 * @return 1 otherwise.
 */
int reservation_validate(DataCenter *dc, Reservation *reservation);

/**
 * Tries to place the reservation on the servers right now. (lock held)
 *
 * @return 0 if the reservation was placed (it is now PENDING in the Data Center).
 * @return 1 if there are not enough free resources at the moment (try again later).
 * @return 2 if it can never succeed (repeated id, no room for more reservations).
 */
int reservation_try_apply(DataCenter *dc, Reservation *reservation);

/**
 * Looks up a reservation by id. (lock held)
 *
 * @return Pointer to the reservation, or NULL. The pointer is only valid
 *         while the lock is held.
 */
Reservation *find_reservation_by_id(DataCenter *dc, const char *reservation_id);

/**
 * Looks up a reservation by its serial number. (lock held)
 *
 * @return Pointer to the reservation, or NULL if it no longer exists.
 */
Reservation *find_reservation_by_serial(DataCenter *dc, unsigned long serial);

/**
 * Called when the process with the given pid (a VM) has ended: gives its
 * resources back to the server, removes it from the server and from its
 * reservation, deletes its directory and, if it was the last VM of the
 * reservation, removes the reservation. Wakes up whoever waits for resources.
 *
 * @param dc Pointer to the Data Center.
 * @param term_vm pid of the terminated VM.
 */
void vm_destroy(DataCenter *dc, pid_t term_vm);

/**
 * Cancels a reservation whose VMs were never launched: gives every resource
 * back, deletes its directories and removes it from the Data Center.
 * (lock held)
 */
void reservation_cancel(DataCenter *dc, Reservation *reservation);

/**
 * Sends a signal to the process group of every launched VM of the reservation
 * (the process group contains the VM and everything it created). (lock held)
 */
void reservation_signal_vms(Reservation *reservation, int sig);

/**
 * Copies the pid of every launched VM of the reservation to out (at most max
 * of them). The pid of a VM is also the id of its process group. (lock held)
 *
 * @return Number of pids copied.
 */
size_t reservation_collect_pids(Reservation *reservation, pid_t *out, size_t max);

/**
 * Sends a signal to the process groups with the given ids.
 */
void signal_groups(const pid_t *pids, size_t count, int sig);

/**
 * Writes in out the given processes and all their descendants (children,
 * grandchildren...), reading the process table in /proc.
 *
 * This is needed because the executable of a VM may launch other processes
 * (e.g. a script running "sleep"), possibly in another process group, that
 * outlive it. So the list is made BEFORE the first signal is sent.
 *
 * @return Number of pids written (at most max).
 */
size_t collect_processes(const pid_t *roots, size_t nroots, pid_t *out, size_t max);

/**
 * Sends a signal to each one of the processes (not to groups).
 */
void signal_processes(const pid_t *pids, size_t count, int sig);

/**
 * Checks if any of the processes is still running. Zombies (already dead,
 * waiting to be collected) do not count.
 *
 * @return 1 if at least one is running, 0 otherwise.
 */
int processes_alive(const pid_t *pids, size_t count);

/**
 * Builds the VM directory path (/tmp/CloudIST/<reservation>/<vm>), creates it
 * along with any missing parent, and recursively copies the VM type's input
 * directory into it. Runs before fork(), so each VM has its own private copy.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int vm_prepare_directory(const char *reservation_id, VM *vm, char *vm_dir, size_t size);

/**
 * Forks one child per VM in the list, recording the pid and state of each
 * one. (lock held, so the waiter thread cannot see a pid that is not
 * recorded yet)
 *
 * VMs that could not be started (fork error) are given back to the Data
 * Center, as if they had finished.
 *
 * @param res Reservation the VMs belong to.
 * @param vms List of VMs to launch (same order as vm_dirs).
 * @param vm_dirs Directory of each VM, already prepared.
 * @param count Number of VMs in the lists.
 *
 * @return 0 if every VM was launched.
 * @return 1 otherwise.
 */
int spawn_all_vms(DataCenter *dc, Reservation *res, VM **vms, char (*vm_dirs)[MAX_PATH_SIZE], size_t count);

#endif // DATACENTER_UTILS__H
