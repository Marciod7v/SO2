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


// Atende UM cliente do princípio ao fim (até ele fazer DISCONNECT ou morrer).
static void handle_session(DataCenter *dc, const char *rqname, const char *resname,
                           unsigned client_id, size_t servers, size_t ram,
                           size_t disk, double cpu) {
    int fd_reqname = open(rqname,O_RDONLY);
    if(fd_reqname == -1){
        perror("Failed to open");
        return;
    }

    int fd_resname = open(resname,O_WRONLY);
    if(fd_resname == -1){
        perror("Failed to open");
        close(fd_reqname);
        return;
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
        return;
    }
    //(void) int has_reservation = 0;
    char my_res[MAX_STRING_SIZE];
    memset(my_res, 0, sizeof(my_res));
    char op;
    int running = 1;
    while (running){
        int ler_op = read_all(fd_reqname,&op,sizeof(op));
        if(ler_op != 1){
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
            int define_result = datacenter_define_VM(dc,&vm);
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
        case RESERVE:{
            char first_info[MAX_STRING_SIZE + sizeof(size_t)];
            int r = read_all(fd_reqname,first_info,sizeof(first_info));
            if(r != 1){
                running = 0;
                break;
            }
            Reservation res;
            memset(&res, 0 ,sizeof(res));
            memcpy(res.id, first_info,MAX_STRING_SIZE);
            memcpy(&res.items_count,first_info + MAX_STRING_SIZE, sizeof(size_t));
            res.id[MAX_STRING_SIZE -1 ] = '\0';
            if(res.items_count == 0 || res.items_count > MAX_RESERVATIONS_ITEMS){
                running = 0;
                break;
            }
            size_t tamanho = res.items_count*(MAX_STRING_SIZE + 2*sizeof(size_t));
            char second_info[tamanho];
            r = read_all(fd_reqname,second_info,tamanho);
            if(r != 1){
                running = 0;
                break;
            }
            for( size_t i = 0; i < res.items_count; i++){
                size_t base = i * (MAX_STRING_SIZE + 2*sizeof(size_t));
                memcpy(res.items[i].vm_type_id, second_info + base, MAX_STRING_SIZE);
                memcpy(&res.items[i].amount, second_info + base + MAX_STRING_SIZE, sizeof(size_t));
                memcpy(&res.items[i].server_id, second_info + base + MAX_STRING_SIZE + sizeof(size_t), sizeof(size_t));
            }
            int res_result = datacenter_reserve(dc, &res);
            char resultado = 0;
            if(res_result == 0){
                pthread_mutex_lock(&dc->lock);
                for(size_t t = 0; t < res.num_vms; t++){
                    res.vms[t]->client_id = (int)client_id;
                }
                pthread_mutex_unlock(&dc->lock);
            }else{
                resultado = 1;
            }
            int w = write_all(fd_resname,&resultado,sizeof(resultado));
            if(w == -1){
                running = 0;
                break;
            }
            break;
        }
        case EXE:{
            char id[MAX_STRING_SIZE];

            int r = read_all(fd_reqname,id, sizeof(id));
            if(r != 1){
                running = 0;
                break;
            }
            id[MAX_STRING_SIZE - 1] = '\0';
            int exe = datacenter_execute(dc, id);
            char resultado = 1;
            if(exe == 0){
                resultado = 0;
            }
            int w = write_all(fd_resname,&resultado,sizeof(resultado));
            if(w == -1){
                running = 0;
                break;
            }
            break;
        }
        case LIST: {
            size_t item_size = (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t) + 1;

            pthread_mutex_lock(&dc->lock);

            size_t n = 0;
            for (size_t s = 0; s < dc->num_servers; s++) {
                n += dc->servers[s].num_hosted_vms;
            }

            size_t total = 1 + sizeof(size_t) + n * item_size;
            char *buf = calloc(1, total);          // já vem a zeros
            if (buf == NULL) {
                pthread_mutex_unlock(&dc->lock);
                char head[1 + sizeof(size_t)];     // resposta de erro: result = 1, num_vms = 0
                memset(head, 0, sizeof(head));
                head[0] = 1;
                if (write_all(fd_resname, head, sizeof(head)) == -1) running = 0;
                break;
            }

            buf[0] = 0;                            // result = sucesso
            memcpy(buf + 1, &n, sizeof(size_t));

            size_t k = 0;
            for (size_t s = 0; s < dc->num_servers; s++) {
                for (size_t j = 0; j < dc->servers[s].num_hosted_vms; j++) {
                    VM *vm = dc->servers[s].hosted_vms[j];
                    size_t base = 1 + sizeof(size_t) + k * item_size;
                    int cid = (int)vm->client_id;
                    size_t sid = vm->server->id;
                    char st = (char)vm->state;

                    memcpy(buf + base, vm->id, MAX_VM_ID_STRING);
                    memcpy(buf + base + (MAX_VM_ID_STRING), vm->type->id, MAX_STRING_SIZE);
                    memcpy(buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE, &cid, sizeof(int));
                    memcpy(buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int), &sid, sizeof(size_t));
                    memcpy(buf + base + (MAX_VM_ID_STRING) + MAX_STRING_SIZE + sizeof(int) + sizeof(size_t), &st, 1);
                    k++;
                }
            }

            pthread_mutex_unlock(&dc->lock);        // lock só durante a cópia

            int w = write_all(fd_resname, buf, total);   // escrita fora do lock
            free(buf);
            if (w == -1) {
                running = 0;
            }
            break;
        }
        default:
            break;
        }
    }

    close(fd_reqname);
    close(fd_resname);
}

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
    // O_RDWR: o servidor também é "escritor" deste FIFO, por isso a leitura
    // nunca devolve fim-de-ficheiro quando um cliente sai.
    int fd_fifo = open(fifoRegistry, O_RDWR);
    if(fd_fifo == -1){
        perror("Failed to open");
        goto cleanup;
    }

    // Um cliente de cada vez (por enquanto): lê um connect, atende, volta ao FIFO.
    while (1) {
        // connect request : op | request pipe name | response pipe name | client_id
        char request[1 + MAX_PIPE_PATH_LENGTH + MAX_PIPE_PATH_LENGTH + sizeof(unsigned int)];

        if (read_all(fd_fifo, request, sizeof(request)) != 1) {
            fprintf(stderr, "Failed to read\n");
            break;
        }

        if (request[0] != CONNECT)
            continue;

        char rqname[MAX_PIPE_PATH_LENGTH];
        char resname[MAX_PIPE_PATH_LENGTH];
        unsigned client_id;
        memcpy(rqname, request + 1, MAX_PIPE_PATH_LENGTH);
        memcpy(resname, request + 1 + MAX_PIPE_PATH_LENGTH, MAX_PIPE_PATH_LENGTH);
        memcpy(&client_id, request + 1 + 2*MAX_PIPE_PATH_LENGTH, sizeof(unsigned int));
        rqname[MAX_PIPE_PATH_LENGTH - 1] = '\0';
        resname[MAX_PIPE_PATH_LENGTH - 1] = '\0';

        printf("Client %u connected\n", client_id);
        handle_session(&dc, rqname, resname, client_id, servers, ram, disk, cpu);
        printf("Client %u disconnected\n", client_id);
    }

    close(fd_fifo);
    result = 0;

cleanup:
    // Stop the waiter and release Data Center resources on every exit path.
    datacenter_destroy(&dc);
    return result;
}
