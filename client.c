// client.c
// Simple interactive client for LangOS
// Compile: gcc -g -O1 -fsanitize=address,undefined -pthread client.c -o client
// Assumes Name Server at NM_IP:NM_PORT. Edit NM_IP/NM_PORT if needed.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <errno.h>

#define BUFFER_SIZE 8192
#define NM_IP "127.0.0.1"
#define NM_PORT 8080

typedef struct {
    char username[64];
    int nm_socket;
    int ss_socket;
} Client;

Client client;

/* send_all */
ssize_t send_all(int sock, const void *buf, size_t len) {
    size_t total = 0;
    const char *p = buf;
    while (total < len) {
        ssize_t s = send(sock, p + total, len - total, 0);
        if (s <= 0) return s;
        total += s;
    }
    return total;
}

/* connect to NM */
int connect_to_nm(void) {
    client.nm_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (client.nm_socket < 0) { perror("socket"); return -1; }
    struct sockaddr_in nm_addr; memset(&nm_addr,0,sizeof(nm_addr));
    nm_addr.sin_family = AF_INET; nm_addr.sin_port = htons(NM_PORT);
    inet_pton(AF_INET, NM_IP, &nm_addr.sin_addr);
    if (connect(client.nm_socket, (struct sockaddr *)&nm_addr, sizeof(nm_addr)) < 0) {
        perror("connect NM"); close(client.nm_socket); return -1;
    }
    return 0;
}

/* connect to SS */
int connect_to_ss(const char *ip, int port) {
    client.ss_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (client.ss_socket < 0) { perror("socket"); return -1; }
    struct sockaddr_in ss_addr; memset(&ss_addr,0,sizeof(ss_addr));
    ss_addr.sin_family = AF_INET; ss_addr.sin_port = htons(port);
    inet_pton(AF_INET, ip, &ss_addr.sin_addr);
    if (connect(client.ss_socket, (struct sockaddr *)&ss_addr, sizeof(ss_addr)) < 0) { perror("connect SS"); close(client.ss_socket); return -1; }
    return 0;
}

void trim_nl(char *s) { size_t n=strlen(s); while(n>0 && (s[n-1]=='\n' || s[n-1]=='\r')) s[--n]='\0'; }

void print_prompt() {
    printf("\n%s@LangOS> ", client.username);
    fflush(stdout);
}

/* VIEW */
void handle_view(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE*4];
    int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return; }
    resp[n] = '\0'; printf("%s\n", resp);
}

/* CREATE */
void handle_create(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n>0) { resp[n]='\0'; printf("%s\n", resp); }
}

/* READ */
void handle_read(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    // NM responds with SS_INFO or error
    char resp[BUFFER_SIZE]; memset(resp,0,sizeof(resp));
    int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return; }
    resp[n] = '\0';
    if (strncmp(resp, "SS_INFO", 7) == 0) {
        char ss_ip[32]; int ss_port;
        if (sscanf(resp, "SS_INFO %31s %d", ss_ip, &ss_port) != 2) { printf("Invalid SS_INFO\n"); return; }
        if (connect_to_ss(ss_ip, ss_port) < 0) { printf("Could not connect to SS\n"); return; }
        // forward READ
        if (send_all(client.ss_socket, cmd, strlen(cmd)) <= 0) { perror("send ss"); close(client.ss_socket); return; }
        char content[BUFFER_SIZE * 8]; memset(content,0,sizeof(content));
        n = recv(client.ss_socket, content, sizeof(content)-1, 0);
        if (n <= 0) printf("(empty or error)\n");
        else { content[n] = '\0'; printf("%s\n", content); }
        close(client.ss_socket);
    } else {
        printf("%s\n", resp);
    }
}

/* WRITE */
void handle_write(char *cmd) {
    // Cmd format expected: WRITE <filename>
    char filename[256];
    if (sscanf(cmd, "WRITE %255s", filename) != 1) { printf("Invalid WRITE\n"); return; }

    // prompt sentence number
    char line[128];
    printf("Enter sentence number to edit (0 for first): ");
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin)) return;
    trim_nl(line);
    int sentence_num = (int)strtol(line, NULL, 10);

    // send to NM with sentence number appended in the request - NM expects WRITE <file> <sentence_num>
    char query[512];
    snprintf(query, sizeof(query), "WRITE %s %d", filename, sentence_num);
    if (send_all(client.nm_socket, query, strlen(query)) <= 0) { perror("send nm"); return; }

    char resp[BUFFER_SIZE]; memset(resp,0,sizeof(resp));
    int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return; }
    resp[n] = '\0';
    if (strncmp(resp, "SS_INFO", 7) != 0) {
        printf("%s\n", resp); return;
    }
    char ss_ip[32]; int ss_port;
    if (sscanf(resp, "SS_INFO %31s %d", ss_ip, &ss_port) != 2) { printf("Invalid SS_INFO\n"); return; }
    if (connect_to_ss(ss_ip, ss_port) < 0) { printf("Could not connect to SS\n"); return; }

    // send WRITE header to SS
    char header[512];
    snprintf(header, sizeof(header), "WRITE %s %d", filename, sentence_num);
    if (send_all(client.ss_socket, header, strlen(header)) <= 0) { perror("send ss"); close(client.ss_socket); return; }

    // await LOCK_ACQUIRED or error
    memset(resp,0,sizeof(resp));
    n = recv(client.ss_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from SS\n"); close(client.ss_socket); return; }
    resp[n] = '\0';
    if (strncmp(resp, "LOCK_ACQUIRED", 13) != 0) { printf("%s\n", resp); close(client.ss_socket); return; }

    printf("Lock acquired. Send updates in format: <word_idx> <new_content>\nType ETIRW when done.\n");
    while (1) {
        printf("Client: "); fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        trim_nl(line);
        if (strlen(line) == 0) continue;
        if (send_all(client.ss_socket, line, strlen(line)) <= 0) { perror("send ss"); break; }
        if (strcmp(line, "ETIRW") == 0) {
            // expect WRITE_COMPLETE or error
            memset(resp,0,sizeof(resp));
            int m = recv(client.ss_socket, resp, sizeof(resp)-1, 0);
            if (m > 0) { resp[m] = '\0'; printf("%s\n", resp); }
            break;
        }
        // expect OK or ERROR
        memset(resp,0,sizeof(resp));
        int m = recv(client.ss_socket, resp, sizeof(resp)-1, 0);
        if (m > 0) { resp[m] = '\0'; if (strncmp(resp, "OK", 2) == 0) { /*silent*/ } else printf("%s\n", resp); }
    }

    close(client.ss_socket);
}

/* INFO */
void handle_info(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n>0) { resp[n]='\0'; printf("%s\n", resp); }
}

/* DELETE */
void handle_delete(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n>0) { resp[n]='\0'; printf("%s\n", resp); }
}

/* STREAM */
void handle_stream(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; memset(resp,0,sizeof(resp));
    int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return; }
    resp[n] = '\0';
    if (strncmp(resp, "SS_INFO", 7) != 0) { printf("%s\n", resp); return; }
    char ss_ip[32]; int ss_port;
    if (sscanf(resp, "SS_INFO %31s %d", ss_ip, &ss_port) != 2) { printf("Invalid SS_INFO\n"); return; }
    if (connect_to_ss(ss_ip, ss_port) < 0) { printf("Could not connect to SS\n"); return; }
    if (send_all(client.ss_socket, cmd, strlen(cmd)) <= 0) { perror("send ss"); close(client.ss_socket); return; }
    while (1) {
        char word[512];
        int m = recv(client.ss_socket, word, sizeof(word)-1, 0);
        if (m <= 0) { printf("\nStorage server disconnected\n"); break; }
        word[m] = '\0';
        if (strcmp(word, "STREAM_END") == 0) { printf("\n"); break; }
        if (strncmp(word, "ERROR", 5) == 0) { printf("\n%s\n", word); break; }
        printf("%s ", word); fflush(stdout);
    }
    close(client.ss_socket);
}

/* LIST */
void handle_list(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n>0) { resp[n]='\0'; printf("%s\n", resp); }
}

/* ACCESS/EXEC/UNDO similar; use generic send to NM, handle SS_INFO for UNDO and EXEC routed flows */
void handle_access(char *cmd) { handle_list(cmd); } // reuse send/recv to NM

/* EXEC - CORRECTED FOR STREAMING OUTPUT */
void handle_exec(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { 
        perror("send"); 
        return; 
    }
    
    // Set a short timeout for the socket. This is necessary because the Name Server 
    // streams the output and then keeps the socket open. The timeout signals the end of the stream.
    struct timeval tv_old;
    socklen_t tv_old_len = sizeof(tv_old);
    // 1. Get current timeout settings to restore them later
    getsockopt(client.nm_socket, SOL_SOCKET, SO_RCVTIMEO, &tv_old, &tv_old_len);

    // 2. Set a short timeout for streaming (e.g., 200ms)
    struct timeval tv_short = { .tv_sec = 0, .tv_usec = 200000 };
    setsockopt(client.nm_socket, SOL_SOCKET, SO_RCVTIMEO, &tv_short, sizeof(tv_short));

    char resp[BUFFER_SIZE + 1];
    int n;
    
    // Loop to read all chunks of data sent by the Name Server until the timeout is hit.
    while (1) {
        // recv returns -1 and sets errno to EWOULDBLOCK/EAGAIN when a timeout occurs
        n = recv(client.nm_socket, resp, BUFFER_SIZE, 0);
        
        if (n > 0) {
            resp[n] = '\0';
            printf("%s", resp);
            fflush(stdout); // Print immediately to show streaming
        } else if (n == 0) {
            // Server closed the connection
            break;
        } else {
            // Check for timeout error
            if (errno == EWOULDBLOCK || errno == EAGAIN) {
                // Timeout occurred, assumed end of streamed response
                break; 
            }
            perror("recv error");
            break;
        }
    }
    
    // 3. Restore original socket options
    setsockopt(client.nm_socket, SOL_SOCKET, SO_RCVTIMEO, &tv_old, sizeof(tv_old));
}

void handle_undo(char *cmd) {
    if (send_all(client.nm_socket, cmd, strlen(cmd)) <= 0) { perror("send"); return; }
    char resp[BUFFER_SIZE]; int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return; }
    resp[n] = '\0';
    if (strncmp(resp, "SS_INFO", 7) != 0) { printf("%s\n", resp); return; }
    char ss_ip[32]; int ss_port;
    if (sscanf(resp, "SS_INFO %31s %d", ss_ip, &ss_port) != 2) { printf("Invalid SS_INFO\n"); return; }
    if (connect_to_ss(ss_ip, ss_port) < 0) { printf("Could not connect to SS\n"); return; }
    if (send_all(client.ss_socket, cmd, strlen(cmd)) <= 0) { perror("send ss"); close(client.ss_socket); return; }
    char r[BUFFER_SIZE]; int m = recv(client.ss_socket, r, sizeof(r)-1, 0);
    if (m > 0) { r[m]='\0'; printf("%s\n", r); }
    close(client.ss_socket);
}

void process_command(char *cmd) {
    if (strncmp(cmd, "VIEW", 4) == 0) handle_view(cmd);
    else if (strncmp(cmd, "CREATE", 6) == 0) handle_create(cmd);
    else if (strncmp(cmd, "READ", 4) == 0) handle_read(cmd);
    else if (strncmp(cmd, "WRITE", 5) == 0) handle_write(cmd);
    else if (strncmp(cmd, "INFO", 4) == 0) handle_info(cmd);
    else if (strncmp(cmd, "DELETE", 6) == 0) handle_delete(cmd);
    else if (strncmp(cmd, "STREAM", 6) == 0) handle_stream(cmd);
    else if (strncmp(cmd, "LIST", 4) == 0) handle_list(cmd);
    else if (strncmp(cmd, "ADDACCESS", 9) == 0 || strncmp(cmd, "REMACCESS", 9) == 0) handle_access(cmd);
    else if (strncmp(cmd, "EXEC", 4) == 0) handle_exec(cmd);
    else if (strncmp(cmd, "UNDO", 4) == 0) handle_undo(cmd);
    else if (strcmp(cmd, "EXIT") == 0 || strcmp(cmd, "QUIT") == 0) {
        printf("Goodbye\n"); close(client.nm_socket); exit(0);
    } else printf("Unknown command\n");
}

int main() {
    printf("LangOS client\nEnter username: ");
    if (!fgets(client.username, sizeof(client.username), stdin)) return 1;
    trim_nl(client.username);
    if (connect_to_nm() != 0) return 1;
    // register client
    char reg[256]; snprintf(reg, sizeof(reg), "REGISTER_CLIENT %s 127.0.0.1 0\n", client.username);
    if (send_all(client.nm_socket, reg, strlen(reg)) <= 0) { perror("send"); return 1; }
    char resp[BUFFER_SIZE];
    int n = recv(client.nm_socket, resp, sizeof(resp)-1, 0);
    if (n <= 0) { printf("No response from NM\n"); return 1; }
    resp[n] = '\0';
    if (strncmp(resp, "ACK", 3) != 0) { printf("Register failed: %s\n", resp); return 1; }
    printf("Connected as %s\n", client.username);

    char line[BUFFER_SIZE];
    while (1) {
        print_prompt();
        if (!fgets(line, sizeof(line), stdin)) break;
        trim_nl(line);
        if (strlen(line) == 0) continue;
        process_command(line);
    }

    close(client.nm_socket);
    return 0;
}