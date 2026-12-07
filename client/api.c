#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <signal.h>

#include "api.h"
#include "parser.h"
#include "filesystem.h"


void pretty_print_cloud_specs(size_t num_servers, size_t ram, size_t disk, double cpus) {
    printf("╔══════════════════════════════════════════╗\n");
    printf("║         CloudIST - Connected!            ║\n");
    printf("╠══════════════════════════════════════════╣\n");
    printf("║                                          ║\n");
    printf("║  Servers       : %-24zu║\n", num_servers);
    printf("║  RAM / Server  : %-24zu║\n", ram);
    printf("║  Disk / Server : %-24zu║\n", disk);
    printf("║  CPUs / Server : %-24.2f║\n", cpus);
    printf("║                                          ║\n");
    printf("╚══════════════════════════════════════════╝\n");
    printf("\n");
}

char *convert_vm_state_to_string(VMState state) {
    switch (state) {
        case VM_STATE_RESERVED:   return "RESERVED";
        case VM_STATE_RUNNING:    return "RUNNING";
        case VM_STATE_TERMINATED: return "TERMINATED";
        default:                  return "UNKNOWN";
    }
}

void print_vm(char * vm_id, char * vm_type_id, size_t server_id, char vm_state) {
    printf("VM ID : %s | VM Type: %s | Server ID: %zu | State: %s\n",
                vm_id,
                vm_type_id,
                server_id,
                convert_vm_state_to_string((VMState) vm_state));
}

// State of the session (a client has a single session).
static int req_fd = -1;
static int resp_fd = -1;
static char req_path[MAX_PIPE_PATH_LENGTH];
static char resp_path[MAX_PIPE_PATH_LENGTH];

// Closes the pipes and deletes them. Only async-signal-safe calls.
static void release_pipes(void) {
    if (req_fd != -1) {
        close(req_fd);
        req_fd = -1;
    }

    if (resp_fd != -1) {
        close(resp_fd);
        resp_fd = -1;
    }

    if (req_path[0] != '\0') {
        unlink(req_path);
        req_path[0] = '\0';
    }

    if (resp_path[0] != '\0') {
        unlink(resp_path);
        resp_path[0] = '\0';
    }
}

void cloudIst_emergency_disconnect(void) {
    if (req_fd != -1) {
        unsigned char opcode = DISCONNECT;
        ssize_t ignored = write(req_fd, &opcode, 1);
        (void) ignored;
    }

    release_pipes();
}

// Sends a whole request to the server (one write, so it is atomic).
static int send_request(const void *msg, size_t size) {
    if (req_fd == -1)
        return 1;

    return write_all(req_fd, msg, size) == 1 ? 0 : 1;
}

// Receives the response result byte: 0 if success, 1 otherwise (also on errors).
static int receive_result(void) {
    char result;

    if (resp_fd == -1 || read_all(resp_fd, &result, 1) != 1)
        return 1;

    return result == 0 ? 0 : 1;
}

int cloudIst_connect(char const* req_pipe_path, char const* resp_pipe_path, char const* server_pipe_path, unsigned int client_id) {
    if (req_fd != -1 || strlen(req_pipe_path) >= MAX_PIPE_PATH_LENGTH ||
        strlen(resp_pipe_path) >= MAX_PIPE_PATH_LENGTH) {
        fprintf(stderr, "Invalid pipe names (maximum %d characters).\n", MAX_PIPE_PATH_LENGTH - 1);
        return 1;
    }

    // If the server dies, writing to its pipes must give an error, not kill us.
    signal(SIGPIPE, SIG_IGN);

    strcpy(req_path, req_pipe_path);
    strcpy(resp_path, resp_pipe_path);

    unlink(req_path);
    unlink(resp_path);

    if (mkfifo(req_path, 0666) != 0 || mkfifo(resp_path, 0666) != 0) {
        perror("Failed to create the client pipes");
        release_pipes();
        return 1;
    }

    int server_fd = open(server_pipe_path, O_WRONLY);
    if (server_fd == -1) {
        perror("Failed to open the server pipe");
        release_pipes();
        return 1;
    }

    unsigned char msg[SIZE_CONNECT_REQ];
    unsigned char *cursor = msg;
    unsigned char opcode = CONNECT;
    int pid = (int) getpid();

    pack_bytes(&cursor, &opcode, 1);
    pack_string(&cursor, req_path, MAX_PIPE_PATH_LENGTH);
    pack_string(&cursor, resp_path, MAX_PIPE_PATH_LENGTH);
    pack_bytes(&cursor, &client_id, sizeof(client_id));
    pack_bytes(&cursor, &pid, sizeof(pid));

    int err = write_all(server_fd, msg, sizeof(msg)) != 1;
    close(server_fd);

    if (err) {
        fprintf(stderr, "Failed to send the connect request.\n");
        release_pipes();
        return 1;
    }

    // Each open waits for the server to open the other end. The order is the
    // same the server uses: requests first, then responses.
    req_fd = open(req_path, O_WRONLY);
    if (req_fd == -1) {
        perror("Failed to open the request pipe");
        release_pipes();
        return 1;
    }

    resp_fd = open(resp_path, O_RDONLY);
    if (resp_fd == -1) {
        perror("Failed to open the response pipe");
        release_pipes();
        return 1;
    }

    unsigned char resp[SIZE_CONNECT_RESP];

    if (read_all(resp_fd, resp, sizeof(resp)) != 1 || resp[0] != 0) {
        fprintf(stderr, "The server refused the connection.\n");
        release_pipes();
        return 1;
    }

    const unsigned char *in = resp + 1;
    size_t num_servers, ram, disk;
    double cpus;

    unpack_bytes(&in, &num_servers, sizeof(size_t));
    unpack_bytes(&in, &ram, sizeof(size_t));
    unpack_bytes(&in, &disk, sizeof(size_t));
    unpack_bytes(&in, &cpus, sizeof(double));

    //Print server's specifications to stdout
    pretty_print_cloud_specs(num_servers, ram, disk, cpus);
    return 0;
}


int cloudIst_disconnect(void){
    if (req_fd == -1)
        return 1;

    unsigned char opcode = DISCONNECT;
    int err = send_request(&opcode, 1);

    release_pipes();
    return err;
}

int cloudIst_define(VMType vm_type) {
    unsigned char msg[1 + MAX_STRING_SIZE + 2 * MAX_PATH_SIZE + 2 * sizeof(size_t) + sizeof(double)];
    unsigned char *cursor = msg;
    unsigned char opcode = DEFINE;

    pack_bytes(&cursor, &opcode, 1);
    pack_string(&cursor, vm_type.id, MAX_STRING_SIZE);
    pack_string(&cursor, vm_type.input_folder, MAX_PATH_SIZE);
    pack_string(&cursor, vm_type.exec_path, MAX_PATH_SIZE);
    pack_bytes(&cursor, &vm_type.required.ram, sizeof(size_t));
    pack_bytes(&cursor, &vm_type.required.disk, sizeof(size_t));
    pack_bytes(&cursor, &vm_type.required.cpu, sizeof(double));

    if (send_request(msg, sizeof(msg)) != 0)
        return 1;

    return receive_result();
}

int cloudIst_reserve(Reservation reservation) {
    if (reservation.items_count > MAX_RESERVATIONS_ITEMS)
        return 1;

    unsigned char msg[1 + MAX_STRING_SIZE + sizeof(unsigned int) + sizeof(size_t) +
                      MAX_RESERVATIONS_ITEMS * (MAX_STRING_SIZE + 2 * sizeof(size_t))];
    unsigned char *cursor = msg;
    unsigned char opcode = RESERVE;

    pack_bytes(&cursor, &opcode, 1);
    pack_string(&cursor, reservation.id, MAX_STRING_SIZE);
    pack_bytes(&cursor, &reservation.timeout, sizeof(unsigned int));
    pack_bytes(&cursor, &reservation.items_count, sizeof(size_t));

    for (size_t i = 0; i < reservation.items_count; i++) {
        pack_string(&cursor, reservation.items[i].vm_type_id, MAX_STRING_SIZE);
        pack_bytes(&cursor, &reservation.items[i].amount, sizeof(size_t));
        pack_bytes(&cursor, &reservation.items[i].server_id, sizeof(size_t));
    }

    if (send_request(msg, (size_t)(cursor - msg)) != 0)
        return 1;

    return receive_result();
}

int cloudIst_run(char *reservation_id) {
    unsigned char msg[1 + MAX_STRING_SIZE];
    unsigned char *cursor = msg;
    unsigned char opcode = EXE;

    pack_bytes(&cursor, &opcode, 1);
    pack_string(&cursor, reservation_id, MAX_STRING_SIZE);

    if (send_request(msg, sizeof(msg)) != 0)
        return 1;

    return receive_result();
}

int cloudIst_list_vms() {
    unsigned char opcode = LIST;

    if (send_request(&opcode, 1) != 0)
        return 1;

    if (receive_result() != 0)
        return 1;

    size_t count;

    if (read_all(resp_fd, &count, sizeof(count)) != 1)
        return 1;

    // The server never has this many VMs: the message would be corrupted.
    if (count > MAX_HOSTED_VMS * 1024)
        return 1;

    for (size_t i = 0; i < count; i++) {
        unsigned char info[SIZE_VM_INFO];

        if (read_all(resp_fd, info, sizeof(info)) != 1)
            return 1;

        const unsigned char *in = info;
        char vm_id[MAX_VM_ID_STRING];
        char vm_type_id[MAX_STRING_SIZE];
        int owner;
        size_t server_id;
        char state;

        unpack_string(&in, vm_id, MAX_VM_ID_STRING);
        unpack_string(&in, vm_type_id, MAX_STRING_SIZE);
        unpack_bytes(&in, &owner, sizeof(int));
        unpack_bytes(&in, &server_id, sizeof(size_t));
        unpack_bytes(&in, &state, 1);

        print_vm(vm_id, vm_type_id, server_id, state);
    }

    return 0;
}


int send_command(ParsedCommand *cmd) {

    switch (cmd->type) {
        case CMD_DEFINE:
            if (cloudIst_define(cmd->data.vmtype)) {
                fprintf(stderr, "Error defining VM type %s\n", cmd->data.vmtype.id);
            } else {
                fprintf(stdout, "Defined VM %s\n", cmd->data.vmtype.id);
            }
            break;

        case CMD_RESERVE:
            if (cloudIst_reserve(cmd->data.reservation)) {
                fprintf(stderr, "Error making reservation %s\n", cmd->data.reservation.id);
            } else {
                fprintf(stdout, "Reserved %s\n", cmd->data.reservation.id);
            }
            break;

        case CMD_EXECUTE:
            if (cloudIst_run(cmd->data.id)) {
                fprintf(stderr, "Failed to execute reservation %s.\n", cmd->data.id);
            } else {
                printf("Running reservation %s\n", cmd->data.id);
            }
            break;

        case CMD_LIST:
            if (cloudIst_list_vms()) {
                fprintf(stderr, "Failed to list VMs.\n");
            }
            break;

        case CMD_WAIT:
            if (cmd->data.delay > 0) {
                printf("Waiting...\n");
                struct timespec delay = {
                    .tv_sec = (time_t)(cmd->data.delay / 1000U),
                    .tv_nsec = (long)(cmd->data.delay % 1000U) * 1000000L
                };
                nanosleep(&delay, NULL);
            }
            break;
            
        case CMD_EMPTY:
            break;

        case CMD_HELP: 
            break;

        case CMD_INVALID:
            return 1;

        case EOC:
            return 1;

    }

    return 0;
}