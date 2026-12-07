#ifndef DATACENTER__H
#define DATACENTER__H

#include <stdio.h>
#include <sys/types.h>
#include <pthread.h>

#include "resources.h"
#include "../common/constants.h"
#include "../common/filesystem.h"
#include "../common/common.h"


typedef struct DataCenter {
    Server *servers;                 // List of Servers.
    size_t num_servers;              // Number of Servers.

    pthread_mutex_t lock;     // Protects shared DataCenter state, including running.
    pthread_cond_t vm_event;  // Broadcast (with lock held) when a VM or a reservation ends.

    VMType vm_types[MAX_VM_TYPES];
    size_t num_vm_types;

    Reservation reservations[MAX_RESERVATIONS];
    size_t num_reservations;
    unsigned long next_serial;   // Serial number given to the next reservation.

    int running;
    pthread_t waiter_tid;
    size_t active_timers;        // Timeout threads still alive (protected by lock).

    size_t local_cores;
} DataCenter;

/**
 * Information about a VM, as sent to the clients by the list operation.
 */
typedef struct VMInfo {
    char vm_id[MAX_VM_ID_STRING];
    char vm_type_id[MAX_STRING_SIZE];
    int client_id;
    size_t server_id;
    char state;                  // A VMState value.
} VMInfo;

/**
 * Initializes a Data Center.
 *
 * @param dc DataCenter being initialized.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_init(DataCenter *dc);

/**
 * Tells the Data Center that the server is going down: whoever waits for
 * resources gives up and the timeout threads stop. Can be called more than once.
 *
 * @param dc Pointer to a Data Center.
 */
void datacenter_stop(DataCenter *dc);

/**
 * Stops the VM waiter, waits for running VMs to finish, and frees the
 * Data Center's allocated resources.
 *
 * @param dc DatacCenter being destroyed.
 */
void datacenter_destroy(DataCenter *dc);

/**
 * Configures a given Data Center, creating its servers.
 *
 * @param dc Pointer to Datacenter being configured.
 * @param num_servers Number of servers of the Data Center.
 * @param resources Pointer to resources of every PC on the Datacenter.
 * @param local_cores Number of local machine cores selected for CloudIST.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_configure(DataCenter *dc, size_t num_servers, Resources *resources, size_t local_cores);

/**
 * Defines a VM for the Data Center
 *
 * @param dc Pointer to a Data Center.
 * @param type Pointer to VM type.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_define_VM(DataCenter *dc, struct VMType *type);

/**
 * Reserves a set of VMs for a given reservation. The reservation must have
 * its client_id, client_pid and timeout filled in.
 *
 * @param dc Pointer to a Data Center.
 * @param reservation Pointer to a Reservation.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_reserve(DataCenter *dc, Reservation *reservation);

/**
 * Executes a reservation, launching the VMs. Returns as soon as the processes
 * are launched. If the reservation has a timeout, a thread is started to
 * terminate the VMs (and notify the client) when the time runs out.
 *
 * @param dc Pointer to a Data Center.
 * @param reservation_id ID of the reservation to execute.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_execute(DataCenter *dc, const char *reservation_id);

/**
 * Takes a snapshot of every VM allocated in the servers (running or not).
 *
 * @param dc Pointer to a Data Center.
 * @param infos Where the (malloc'ed) array of VMs is stored. The caller must
 *              free it. It is NULL when there are no VMs.
 * @param count Where the number of VMs in the array is stored.
 *
 * @return 0 on success.
 * @return 1 on error.
 */
int datacenter_list_vms(DataCenter *dc, VMInfo **infos, size_t *count);

/**
 * Ends the session of a client: its reservations that are not running are
 * deleted immediately (resources are given back); the ones that are running
 * are kept, but they stop being linked to the client. VM types are kept.
 *
 * @param dc Pointer to a Data Center.
 * @param client_id Id of the client whose session ended.
 */
void datacenter_end_session(DataCenter *dc, int client_id);

#endif // DATACENTER__H
