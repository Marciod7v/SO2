#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include "api.h"
#include "parser.h"
#include "filesystem.h"

static int fd_req_pipe;
static int fd_res_pipe;
static char req_name[MAX_PIPE_PATH_LENGTH];
static char res_name[MAX_PIPE_PATH_LENGTH];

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

int cloudIst_connect(char const* req_pipe_path, char const* resp_pipe_path, char const* server_pipe_path, unsigned int client_id) {
    
    //TODO: create pipes and connect to the server through the server_pipe_path
    if(strlen(req_pipe_path) >= MAX_PIPE_PATH_LENGTH || strlen(resp_pipe_path) >= MAX_PIPE_PATH_LENGTH){
        fprintf(stderr,"Failed to connect\n");
        return 1;
    }
    if(unlink(req_pipe_path) && errno != ENOENT){
        perror("Failed");
        return 1;
    }
    if(mkfifo(req_pipe_path,0640) == -1){
        perror("failed to create fifo");
        return 1;
    }
    if(unlink(resp_pipe_path) && errno != ENOENT){
        perror("failed");
        return 1;
    }
    if(mkfifo(resp_pipe_path,0640)== -1){
        perror("failed to create fifo");
        return 1;
    }
    char request[1 + MAX_PIPE_PATH_LENGTH + MAX_PIPE_PATH_LENGTH + sizeof(unsigned int)];
    memset(request,0,sizeof(request));
    request[0] = CONNECT;
    memcpy(request + 1, req_pipe_path, strlen(req_pipe_path));
    memcpy(request + 1 + MAX_PIPE_PATH_LENGTH,resp_pipe_path, strlen(resp_pipe_path));
    memcpy(request + 1 + 2*MAX_PIPE_PATH_LENGTH, &client_id, sizeof(client_id));
    int fd_server = open(server_pipe_path,O_WRONLY);
    if(fd_server == -1){
        perror("failed to open");
        return 1;
    }

    int server_write = write_all(fd_server,request,sizeof(request));
    if(server_write == -1){
        fprintf(stderr,"Failed to write\n");
        close(fd_server);
        return 1;
    }
    close(fd_server);

    fd_req_pipe = open(req_pipe_path,O_WRONLY);
    if(fd_req_pipe == -1){
        perror("Failed to open");
        return 1;
    }

    fd_res_pipe = open(resp_pipe_path,O_RDONLY);
    if(fd_res_pipe == -1){
        perror("Failed to open");
        close(fd_req_pipe);
        return 1;
    }
    char response[1 + 3*sizeof(size_t) + sizeof(double)];
    int read_response = read_all(fd_res_pipe,response,sizeof(response));
    if(read_response != 1){
        fprintf(stderr,"Failed to read\n");
        close(fd_req_pipe);
        close(fd_res_pipe);
        return 1;
    }
    // TODO: These values should be initialized with data received from the server
    size_t num_servers = 0, ram = 0, disk = 0;
    double cpus = 0.0;
    if(response[0] != 0 ){
        fprintf(stderr,"Server refused connection\n");
        close(fd_req_pipe);
        close(fd_res_pipe);
        return 1;
    }
    memcpy(&num_servers,response + 1, sizeof(size_t));
    memcpy(&ram, response + 1 + sizeof(size_t), sizeof(size_t));
    memcpy(&disk, response + 1 + 2*sizeof(size_t), sizeof(size_t));
    memcpy(&cpus, response + 1 + 3*sizeof(size_t), sizeof(double));
    strcpy(req_name,req_pipe_path);
    strcpy(res_name,resp_pipe_path);
    //Print server's specifications to stdout
    pretty_print_cloud_specs(num_servers, ram, disk, cpus);
    return 0;
}


int cloudIst_disconnect(void){
    //close pipes
    char disconnect = DISCONNECT;
    int ret = 0;
    int write_dis = write_all(fd_req_pipe,&disconnect,sizeof(disconnect));
    if (write_dis == -1){
        fprintf(stderr,"Failed to disconnect\n");
        ret = 1;
    }
    close(fd_req_pipe);
    close(fd_res_pipe);

    if(unlink(req_name) && errno != ENOENT){
        perror("Failed to unlink");
        ret = 1;
    }
    if(unlink(res_name) && errno != ENOENT){
        perror("Failed to unlink");
        ret = 1;
    }
    return ret;
}

int cloudIst_define(VMType vm_type) {
    
    char request[1 + MAX_STRING_SIZE + MAX_PATH_SIZE + MAX_PATH_SIZE + sizeof(size_t) + sizeof(size_t) + sizeof(double)];
    memset(request,0,sizeof(request));
    request[0] = DEFINE;
    memcpy(request + 1, vm_type.id, strlen(vm_type.id));
    memcpy(request + 1 + MAX_STRING_SIZE, vm_type.input_folder,  strlen(vm_type.input_folder));
    memcpy(request + 1 + MAX_STRING_SIZE + MAX_PATH_SIZE, vm_type.exec_path, strlen(vm_type.exec_path));
    memcpy(request + 1 + MAX_STRING_SIZE + 2*MAX_PATH_SIZE, &vm_type.required.ram, sizeof(vm_type.required.ram));
    memcpy(request + 1 + MAX_STRING_SIZE + 2*MAX_PATH_SIZE + sizeof(size_t), &vm_type.required.disk, sizeof(vm_type.required.disk));
    memcpy(request + 1 + MAX_STRING_SIZE + 2*MAX_PATH_SIZE + sizeof(size_t) + sizeof(size_t), &vm_type.required.cpu, sizeof(vm_type.required.cpu));
    int write_vm = write_all(fd_req_pipe,request,sizeof(request));
    if(write_vm == -1){
        fprintf(stderr,"Failed to write\n");
        return 1;
    }
    char resultado;
    int read_vm = read_all(fd_res_pipe,&resultado,sizeof(resultado));
    if(read_vm != 1){
        fprintf(stderr,"Failed to read\n");
        return 1;
    }
    if(resultado != 0 ){
        return 1;
    }
    return 0;
}

int cloudIst_reserve(Reservation reservation) {
    
    char request[1 + MAX_STRING_SIZE + sizeof(size_t) + MAX_RESERVATIONS_ITEMS * (MAX_STRING_SIZE + 2*sizeof(size_t))];
    
    memset(request,0, sizeof(request));
    request[0] = RESERVE;
    memcpy(request + 1, reservation.id,strlen(reservation.id));
    memcpy(request + 1 + MAX_STRING_SIZE, &reservation.items_count, sizeof(reservation.items_count));
    
    for(size_t i = 0; i < reservation.items_count; i++){
        size_t base = 1 + MAX_STRING_SIZE + sizeof(size_t)
                  + i * (MAX_STRING_SIZE + 2 * sizeof(size_t));

        memcpy(request + base, reservation.items[i].vm_type_id, strlen(reservation.items[i].vm_type_id));
        
        memcpy(request + base + MAX_STRING_SIZE, &reservation.items[i].amount, sizeof(size_t));
        
        memcpy(request + base + MAX_STRING_SIZE + sizeof(size_t), &reservation.items[i].server_id, sizeof(size_t));
    }
    
    size_t used = 1 + MAX_STRING_SIZE + sizeof(size_t) + reservation.items_count*(MAX_STRING_SIZE + 2*sizeof(size_t));
    int w = write_all(fd_req_pipe,request,used);
    
    if( w == -1 ){
        fprintf(stderr,"Failed to write\n");
        return 1;
    }

    char resultado;
    int r = read_all(fd_res_pipe,&resultado, sizeof(resultado));
    
    if(r != 1){
        fprintf(stderr,"Failed to read\n");
        return 1;
    }

    if(resultado != 0){
        return 1;
    }

    return 0;
}

int cloudIst_run(char *reservation_id) {
    
    if(strlen(reservation_id) >= MAX_STRING_SIZE){
        return 1;
    }

    char request[1 + MAX_STRING_SIZE];

    memset(request, 0 , sizeof(request));
    request[0] = EXE;

    memcpy(request + 1, reservation_id, strlen(reservation_id));
    int w = write_all(fd_req_pipe,request,sizeof(request));
    if(w == -1){
        fprintf(stderr,"Failed to write\n");
        return 1;
    }
    char result;
    int r = read_all(fd_res_pipe,&result,sizeof(result));

    if(r != 1){
        fprintf(stderr,"Failed to read\n");
        return 1;
    }
    if(result != 0){
        return 1;
    }
    return 0;
}

int cloudIst_list_vms() {
   char list = LIST;
   int w = write_all(fd_req_pipe,&list, sizeof(list));
   if(w == -1){
    fprintf(stderr,"Failed to write\n");
    return 1;
   }
   char head[1 + sizeof(size_t)];
   int r = read_all(fd_res_pipe,head,sizeof(head));
   if(r != 1){
    fprintf(stderr,"Failed to read\n");
    return 1;
   }
   if( head[0] != 0){
    fprintf(stderr,"Server denied\n");
    return 1;
   }
   size_t num_vms = 0;
   memcpy(&num_vms, head + 1, sizeof(size_t));
   if(num_vms == 0){
    return 0;
   }
   size_t item_size = (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t) + 1;
   size_t total = num_vms * item_size;
   char *buf = malloc(total);
   if(buf == NULL){
    return 1;
   }
   int rI = read_all(fd_res_pipe,buf, total);
   if(rI != 1){
    free(buf);
    return 1;
   }
   for(size_t i = 0; i < num_vms; i++){
    size_t base = i * item_size;
    char vm_id[MAX_VM_ID_STRING];
    char vm_type_id[MAX_STRING_SIZE];
    int client_id;
    size_t server_id;
    char vm_state;

    memcpy(vm_id, buf + base,(MAX_VM_ID_STRING));
    memcpy(vm_type_id, buf + base + (MAX_VM_ID_STRING), MAX_STRING_SIZE);
    memcpy(&client_id, buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE, sizeof(int));
    memcpy(&server_id, buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int), sizeof(size_t));
    memcpy(&vm_state, buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t), 1);
    
    vm_id[MAX_VM_ID_STRING - 1] = '\0';
    vm_type_id[MAX_STRING_SIZE - 1] = '\0';
    print_vm(vm_id, vm_type_id, server_id, vm_state);
    }
    free(buf);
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
            } else {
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