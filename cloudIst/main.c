#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <fcntl.h>

#include "parser.h"
#include "datacenter.h"
#include "../common/constants.h"
#include "../common/filesystem.h"
#include <sys/stat.h>
#include <errno.h>
#include"../common/protocol.h"

int main(int argc, char **argv){
    DataCenter dc;
    if(datacenter_init(&dc)) {
       return 1;
    }

    int result = 1;
    if (argc != 8 ) {
        fprintf(stderr, "Usage: %s <servers> <ram> <disk> <cpus> <num_cores> <max_clients> <fifo_registry>\n", argv[0]);
        goto cleanup;
     }

    size_t servers;
    size_t ram;
    size_t disk;
    double cpu;
    size_t num_cores;
    size_t max_clients;
    char * fifoRegistry;

    if (parse_size_t_arg(argv[1], &servers) != 0 ||
            parse_size_t_arg(argv[2], &ram) != 0 ||
            parse_size_t_arg(argv[3], &disk) != 0 ||
            parse_double_arg(argv[4], &cpu) != 0 ||
            parse_size_t_arg(argv[5], &num_cores) != 0 ||
            parse_size_t_arg(argv[6], &max_clients) != 0 ||
            num_cores == 0 || max_clients == 0) {
        fprintf(stderr, "Invalid command line arguments.\n");
        goto cleanup;
    }

    fifoRegistry = argv[7];

    if (strlen(fifoRegistry) >= MAX_PIPE_PATH_LENGTH) {
        fprintf(stderr, "Invalid pipe size.\n");
        goto cleanup;
    }

    Resources resources = {
    .ram = ram,
    .disk = disk,
    .cpu = cpu
    };

    if(datacenter_configure(&dc, servers, &resources,num_cores) != 0){
        fprintf(stderr, "Failed to configure Data Center.\n");
        goto cleanup;
    }
    // remover o resto do fifo da ultima utilização
    // não é erro se falhar
    if(unlink(fifoRegistry) && errno != ENOENT){
        perror("Failed to unlink");
        goto cleanup;
    }
    //criar novo fifo onde os clientes mandam os connect requests
    //permissão 0640 para ler e escrever o grupo so lê
    if(mkfifo(fifoRegistry,0640) == -1){
        perror("Failed to make fifo");
        goto cleanup;
    }
    printf("Process has started\n");
    // abrir e ler a fifo e caso de falha bloqueia
    int fd_fifo = open(fifoRegistry, O_RDONLY);
    if(fd_fifo == -1){
        perror("Failed to open");
        goto cleanup;
    }
    // connect request : op | request pipe name | response pipe name | client_id
    char request[1 + MAX_PIPE_PATH_LENGTH + MAX_PIPE_PATH_LENGTH + sizeof(unsigned int) ]; // aqui garda o opcode, name reques, name response, client id
    //leitura caso seja diferente de 1 erro
    int read_result = read_all(fd_fifo, request, sizeof(request));
    if(read_result != 1 ){
        fprintf(stderr,"Failed to read\n");
        close(fd_fifo);
        goto cleanup;
    }
    // apanhar os argumentos do connect e imprimir por enqaunto
    char rqname[MAX_PIPE_PATH_LENGTH];
    char resname[MAX_PIPE_PATH_LENGTH];
    unsigned client_id;
    memcpy(rqname, request + 1, MAX_PIPE_PATH_LENGTH);
    memcpy(resname,request + 1 + MAX_PIPE_PATH_LENGTH, MAX_PIPE_PATH_LENGTH);
    memcpy(&client_id, request + 1 + 2*MAX_PIPE_PATH_LENGTH, sizeof(unsigned int));
    
    printf("%d %s %s %u\n",request[0], rqname, resname, client_id);
    close(fd_fifo);

    int fd_reqname = open(rqname,O_RDONLY);
    if(fd_reqname == -1){
        perror("Failed to open");
        goto cleanup;
    }

    int fd_resname = open(resname,O_WRONLY);
    if(fd_resname == -1){
        perror("Failed to open");
        close(fd_reqname);
        goto cleanup;
    }
    char response[1 + sizeof(size_t)+ sizeof(size_t) + sizeof(size_t) + sizeof(double)];
    response[0] = 0;
    memcpy(response + 1, &servers,sizeof(servers));
    memcpy(response + 1 + sizeof(size_t), &ram, sizeof(ram));
    memcpy(response + 1 + 2*sizeof(size_t), &disk, sizeof(disk));
    memcpy(response + 1 + 3*sizeof(size_t), &cpu, sizeof(cpu));
    
    int write_response = write_all(fd_resname, response,sizeof(response));
    if(write_response == -1){
        fprintf(stderr,"Failed to write\n");
        close(fd_reqname);
        close(fd_resname);
        goto cleanup;
    }
    char op;
    int running = 1;
    while (running){
        int ler_op = read_all(fd_reqname,&op,sizeof(op));
        if(ler_op != 1){
            fprintf(stderr,"Failed to read\n");
            close(fd_reqname);
            close(fd_resname);
            result = 1;
            running = 0;
            break;

        }
        switch(op)
        {
        case DISCONNECT:
            running = 0;
            break;
        case DEFINE:{
            char resto[ MAX_STRING_SIZE + MAX_PATH_SIZE + MAX_PATH_SIZE + sizeof(size_t) + sizeof(size_t) + sizeof(double)];
            int read_define = read_all(fd_reqname,resto,sizeof(resto));
            if(read_define != 1){
                running = 0;
                break;
            }
            VMType vm;
            memset(&vm,0,sizeof(vm));

            memcpy(vm.id,resto,MAX_STRING_SIZE);
            memcpy(vm.input_folder, resto + MAX_STRING_SIZE, MAX_PATH_SIZE);
            memcpy(vm.exec_path, resto + MAX_STRING_SIZE + MAX_PATH_SIZE, MAX_PATH_SIZE);
            memcpy(&vm.required.ram, resto + MAX_STRING_SIZE + 2*MAX_PATH_SIZE, sizeof(size_t));
            memcpy(&vm.required.disk, resto + MAX_STRING_SIZE + 2*MAX_PATH_SIZE + sizeof(size_t), sizeof(size_t));
            memcpy(&vm.required.cpu, resto + MAX_STRING_SIZE + 2*MAX_PATH_SIZE + sizeof(size_t) + sizeof(size_t),sizeof(double));
            int define_result = datacenter_define_VM(&dc,&vm);
            char resultado = 0;
            if( define_result != 0){
                resultado = 1;
            }
            int res_write = write_all(fd_resname,&resultado,sizeof(resultado));
            if(res_write == -1){
                running = 0;
                break;
            }
            break;
        }
        default:
            break;
        }
    }

    close(fd_reqname);
    close(fd_resname);

    result = 0;
    

cleanup:
    // Stop the waiter and release Data Center resources on every exit path.
    datacenter_destroy(&dc);
    return result;
}