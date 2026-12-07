#ifndef COMMON__H
#define COMMON__H
#include <stddef.h>
#include <string.h>
#include <pthread.h>
#include <sys/types.h>

#include "constants.h"

typedef struct {
    size_t ram;  // RAM in GB
    size_t disk; // Disk Space in GB
    double cpu;  // Number of cores/Vcpu
} Resources;

typedef struct VMType{
    char id[MAX_STRING_SIZE];        // Id of VM type. eg: "V1"
    char input_folder[MAX_PATH_SIZE];  // Folder with input for executable
    char exec_path[MAX_PATH_SIZE];     // Path for executable
    Resources required;
} VMType;

typedef enum {
    VM_STATE_RESERVED,   // placed on a Server, process not started yet (waiting for 'A' command)
    VM_STATE_RUNNING,    // process launched (fork()/exec() called), `pid` is valid
    VM_STATE_TERMINATED  // wait() called, process finished
} VMState;

typedef struct Server Server;

typedef struct VM {
  char id[MAX_VM_ID_STRING]; // VM id. eg: "R1_V1_1"
  VMType *type;   // VM type.
  Server *server; // Server where the VM is placed.
  pid_t pid;      // PID of executable file.
  VMState state;  // State of the VM.
  int client_id;  // Id of the client that made the reservation of this VM.
} VM;

typedef struct Server {
    size_t id;             // Server ID (0, 1, 2, ...)
    Resources total;       // Resources that Server has.
    Resources available;   // Resources still available.

    VM *hosted_vms[MAX_HOSTED_VMS];
    size_t num_hosted_vms;

    pthread_mutex_t lock;
} Server;

typedef enum {
    RES_STATE_PENDING,   // Reserved via 'R', waiting for 'A'
    RES_STATE_RUNNING,   // 'A' was called
    RES_STATE_FINISHED   // All VMs in this reservation have terminated
} ReservationState;

typedef struct ReservationPair {
    char vm_type_id[MAX_STRING_SIZE]; // VM type. e.g: "V1"
    size_t amount;                    // Amount of VMs with the given type being reserved.
    size_t server_id;                 // Server where each VM will be running on.

    VMType *vm_type;                   // Used for search optimization.
} ReservationItem;

typedef struct Reservation {
    char id[MAX_STRING_SIZE];                    // id of reservation.

    ReservationItem items[MAX_RESERVATIONS_ITEMS];  // List of reservations items
    size_t items_count;

    VM *vms[MAX_RESERVATION_VMS];                   // List of VMs in this reservation.
    size_t num_vms;                                 // Number of VMs in this reservation.
    size_t running_vms;
    ReservationState state;                         // State of the reservation.

    unsigned int timeout;   // Max seconds the VMs may run (0 = no limit).
    int client_id;          // Client that made the reservation.
    pid_t client_pid;       // PID of that client (0 once the client is gone).
    unsigned long serial;   // Unique number given by the server to each reservation.
} Reservation;


/* ------------------------------------------------------------------------ *
 * Client <-> server protocol (shared by the client and the server).
 *
 * Messages are plain concatenations of their fields (no padding between
 * them), exactly as described in the project statement:
 *
 *  CONNECT    req : op | char[40] req_pipe | char[40] resp_pipe |
 *                   unsigned int client_id | int client_pid
 *             resp: char result | size_t servers | size_t ram | size_t disk | double cpus
 *  DISCONNECT req : op                                         (no response)
 *  DEFINE     req : op | char[40] id | char[1024] input_folder | char[1024] exec_path |
 *                   size_t ram | size_t disk | double cpu
 *             resp: char result
 *  RESERVE    req : op | char[40] id | unsigned int timeout | size_t items_count |
 *                   { char[40] vm_type_id | size_t amount | size_t server_id }[items_count]
 *             resp: char result
 *  RUN        req : op | char[40] reservation_id
 *             resp: char result
 *  LIST       req : op
 *             resp: char result | size_t num_vms |
 *                   { char[44] vm_id | char[40] vm_type_id | int client_id |
 *                     size_t server_id | char state }[num_vms]
 *
 * result == 0 means success, anything else means failure.
 * ------------------------------------------------------------------------ */

// Opcodes for client-server communication
typedef enum {
  CONNECT = 1,
  DISCONNECT = 2,
  DEFINE = 3,
  RESERVE = 4,
  EXE = 5,
  LIST = 6,
  NOOP = 7
} Opcode;

#define SIZE_CONNECT_REQ  (1 + 2 * MAX_PIPE_PATH_LENGTH + sizeof(unsigned int) + sizeof(int))
#define SIZE_CONNECT_RESP (1 + 3 * sizeof(size_t) + sizeof(double))

#define SIZE_VM_INFO (MAX_VM_ID_STRING + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t) + 1)

// Appends n bytes to a message that is being built; moves the cursor.
static inline void pack_bytes(unsigned char **cursor, const void *src, size_t n) {
  memcpy(*cursor, src, n);
  *cursor += n;
}

// Appends a string in a fixed-size field, filling the rest with '\0'.
static inline void pack_string(unsigned char **cursor, const char *src, size_t field_size) {
  size_t len = strnlen(src, field_size - 1);

  memcpy(*cursor, src, len);
  memset(*cursor + len, 0, field_size - len);
  *cursor += field_size;
}

// Reads n bytes from a received message; moves the cursor.
static inline void unpack_bytes(const unsigned char **cursor, void *dst, size_t n) {
  memcpy(dst, *cursor, n);
  *cursor += n;
}

// Reads a fixed-size string field. The result is always '\0' terminated.
static inline void unpack_string(const unsigned char **cursor, char *dst, size_t field_size) {
  memcpy(dst, *cursor, field_size);
  dst[field_size - 1] = '\0';
  *cursor += field_size;
}

#endif // COMMON_H
