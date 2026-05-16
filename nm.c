// nameserver.c
// Simple Name Server for the LangOS project
// Compile: gcc -g -O1 -fsanitize=address,undefined -pthread nameserver.c -o nameserver

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <time.h>
#include <errno.h>
#include <stdarg.h>
#include <sys/stat.h> // Required for chmod

#define MAX_CLIENTS 200
#define MAX_SS 64
#define MAX_FILES 2000
#define MAX_PATH_LEN 256
#define MAX_USERS 256
#define BUFFER_SIZE 8192
#define DEFAULT_PORT 8080

typedef struct {
    char username[64];
    char ip[16];
    int port;
    int socket;
    int active;
} ClientInfo;

typedef struct {
    char ip[16];
    int nm_port;
    int client_port;
    int socket;
    int active;
    int file_count;
    char files[MAX_FILES][MAX_PATH_LEN];
} StorageServerInfo;

typedef struct {
    char filename[MAX_PATH_LEN];
    char owner[64];
    int ss_index;
    time_t created;
    time_t last_modified;
    time_t last_accessed;
    int size;
    char read_users[MAX_USERS][64];
    char write_users[MAX_USERS][64];
    int read_count;
    int write_count;
} FileMeta;

typedef struct {
    ClientInfo clients[MAX_CLIENTS];
    StorageServerInfo servers[MAX_SS];
    FileMeta files[MAX_FILES];
    int client_count;
    int server_count;
    int file_count;
    pthread_mutex_t lock;
} NameServer;

NameServer nm;
FILE *log_file = NULL;

void log_message(const char *format, ...) {
    time_t now;
    char timestamp[64];
    char message[1024];
    va_list args;

    time(&now);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", localtime(&now));

    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);

    printf("[%s] %s\n", timestamp, message);
    if (log_file) {
        fprintf(log_file, "[%s] %s\n", timestamp, message);
        fflush(log_file);
    }
}

ssize_t send_all(int sockfd, const void *buf, size_t len) {
    size_t total = 0;
    const char *p = buf;
    while (total < len) {
        ssize_t s = send(sockfd, p + total, len - total, 0);
        if (s <= 0) return s;
        total += s;
    }
    return total;
}

static void trim_nl(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r')) s[--n] = '\0';
}

int find_client_by_socket(int sock) {
    for (int i = 0; i < nm.client_count; i++) {
        if (nm.clients[i].socket == sock && nm.clients[i].active) return i;
    }
    return -1;
}

int find_client_by_name(const char *name) {
    for (int i = 0; i < nm.client_count; i++) {
        if (nm.clients[i].active && strcmp(nm.clients[i].username, name) == 0) return i;
    }
    return -1;
}

int find_file(const char *filename) {
    for (int i = 0; i < nm.file_count; i++) {
        if (strcmp(nm.files[i].filename, filename) == 0) return i;
    }
    return -1;
}

// =========================================================================
// NEW HELPER FUNCTION FOR EXEC/VIEW FILE RETRIEVAL
// =========================================================================

/**
 * Fetches the entire file content from the assigned Storage Server's client port.
 * NOTE: This function temporarily drops the nm.lock, so caller must re-acquire it.
 */
char* fetch_file_content_for_exec(int ss_idx, const char *filename) {
    // 1. Check SS validity and status
    if (ss_idx < 0 || ss_idx >= nm.server_count || !nm.servers[ss_idx].active) {
        return strdup("ERROR Storage server unavailable");
    }

    // 2. Set up connection details
    char *ss_ip = nm.servers[ss_idx].ip;
    int ss_port = nm.servers[ss_idx].client_port;

    // 3. Temporarily unlock to prevent deadlocks while waiting on SS connection
    pthread_mutex_unlock(&nm.lock); 
    
    char *content_buffer = NULL;
    int temp_fd = -1;

    // Connect to SS client port
    temp_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (temp_fd >= 0) {
        struct sockaddr_in ss_addr;
        ss_addr.sin_family = AF_INET;
        ss_addr.sin_port = htons(ss_port);
        inet_pton(AF_INET, ss_ip, &ss_addr.sin_addr);
        
        // Set a reasonable timeout for the connection and read
        struct timeval timeout = { .tv_sec = 3, .tv_usec = 0 }; 
        setsockopt(temp_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        
        if (connect(temp_fd, (struct sockaddr *)&ss_addr, sizeof(ss_addr)) == 0) {
            // Request file content
            char cmd[MAX_PATH_LEN + 10];
            snprintf(cmd, sizeof(cmd), "READ %s\n", filename);
            send_all(temp_fd, cmd, strlen(cmd));
            
            content_buffer = malloc(BUFFER_SIZE * 4); // Max 32KB content
            if (content_buffer) {
                int n = recv(temp_fd, content_buffer, BUFFER_SIZE * 4 - 1, 0);
                if (n > 0) {
                    content_buffer[n] = '\0';
                } else {
                    free(content_buffer);
                    content_buffer = strdup("ERROR SS read failed or timeout");
                }
            }
        } else {
            content_buffer = strdup("ERROR Could not connect to Storage Server");
        }
        close(temp_fd);
    } else {
        content_buffer = strdup("ERROR Failed to create socket");
    }
    
    // Re-lock before returning
    pthread_mutex_lock(&nm.lock); 

    return content_buffer;
}

// =========================================================================

void handle_register_ss(int sock, char *buf) {
    char ip[16];
    int nm_port, client_port, file_count;
    if (sscanf(buf, "REGISTER_SS %15s %d %d %d", ip, &nm_port, &client_port, &file_count) != 4) {
        send_all(sock, "ERROR Invalid REGISTER_SS\n", 26);
        return;
    }

    pthread_mutex_lock(&nm.lock);

    if (nm.server_count >= MAX_SS) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR Max servers reached\n", 26);
        return;
    }

    int ss_idx = nm.server_count++;
    strncpy(nm.servers[ss_idx].ip, ip, sizeof(nm.servers[ss_idx].ip)-1);
    nm.servers[ss_idx].nm_port = nm_port;
    nm.servers[ss_idx].client_port = client_port;
    nm.servers[ss_idx].socket = sock;
    nm.servers[ss_idx].active = 1;
    nm.servers[ss_idx].file_count = 0;

    pthread_mutex_unlock(&nm.lock);

    send_all(sock, "ACK\n", 4);

    for (int i = 0; i < file_count; i++) {
        char filename[MAX_PATH_LEN];
        ssize_t n = recv(sock, filename, sizeof(filename) - 1, 0);
        if (n <= 0) break;
        filename[n] = '\0';
        trim_nl(filename);

        pthread_mutex_lock(&nm.lock);
        if (nm.servers[ss_idx].file_count < MAX_FILES && nm.file_count < MAX_FILES) {
            strncpy(nm.servers[ss_idx].files[nm.servers[ss_idx].file_count++], filename, MAX_PATH_LEN-1);
            int file_idx = find_file(filename);
            if (file_idx == -1) {
                file_idx = nm.file_count++;
                strncpy(nm.files[file_idx].filename, filename, MAX_PATH_LEN-1);
                strncpy(nm.files[file_idx].owner, "system", sizeof(nm.files[file_idx].owner)-1);
                nm.files[file_idx].ss_index = ss_idx;
                nm.files[file_idx].created = time(NULL);
                nm.files[file_idx].last_modified = time(NULL);
                nm.files[file_idx].last_accessed = time(NULL);
                nm.files[file_idx].size = 0;
                nm.files[file_idx].read_count = 0;
                nm.files[file_idx].write_count = 0;
            } else {
                nm.files[file_idx].ss_index = ss_idx;
            }
        }
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ACK\n", 4);
    }

    log_message("Storage Server registered: %s:%d (client_port=%d) - files=%d",
                ip, nm_port, client_port, nm.servers[ss_idx].file_count);
}

void handle_register_client(int sock, char *buf) {
    char username[64], ip[16];
    int port;
    if (sscanf(buf, "REGISTER_CLIENT %63s %15s %d", username, ip, &port) < 3) {
        send_all(sock, "ERROR Invalid REGISTER_CLIENT\n", 30);
        return;
    }

    pthread_mutex_lock(&nm.lock);
    if (nm.client_count >= MAX_CLIENTS) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR Max clients reached\n", 26);
        return;
    }
    int idx = nm.client_count++;
    strncpy(nm.clients[idx].username, username, sizeof(nm.clients[idx].username)-1);
    strncpy(nm.clients[idx].ip, ip, sizeof(nm.clients[idx].ip)-1);
    nm.clients[idx].port = port;
    nm.clients[idx].socket = sock;
    nm.clients[idx].active = 1;
    pthread_mutex_unlock(&nm.lock);

    char resp[128];
    snprintf(resp, sizeof(resp), "ACK %s\n", username);
    send_all(sock, resp, strlen(resp));

    log_message("Client registered: %s from %s:%d", username, ip, port);
}
////////////////////////////////////////////////////////
void handle_view(int socket, char *buffer) {
    int client_idx = find_client_by_socket(socket);
    if (client_idx == -1) {
        send(socket, "ERROR: Client not registered", 28, 0);
        return;
    }
    
    char *username = nm.clients[client_idx].username;
    
    // Parse flags - support both "-al" and "-la" combinations
int show_all = 0;
int show_details = 0;

// Skip "VIEW" and any whitespace to find flags
char *p = buffer + 4; // Skip "VIEW"
while (*p == ' ' || *p == '\t') p++; // Skip whitespace

// Look for '-' character
if (*p == '-') {
    p++; // Move past the '-'
    // Check each character after '-'
    while (*p != '\0' && *p != ' ' && *p != '\t') {
        if (*p == 'a' || *p == 'A') show_all = 1;      // Case insensitive
        if (*p == 'l' || *p == 'L') show_details = 1;  // Case insensitive
        p++;
    }
}

char response[BUFFER_SIZE * 4] = "";
    if (show_details) {
        strcat(response, "------------------------------------------------------------------------------------\n");
        strcat(response, "| Filename       | Words | Chars | Last Access Time    | Owner      |\n");
        strcat(response, "|----------------|-------|-------|---------------------|------------|\n");
    }
    
    pthread_mutex_lock(&nm.lock);
    
    for (int i = 0; i < nm.file_count; i++) {
        // Check access permissions
        if (show_all || has_read_access(i, username)) {
            if (show_details) {
                // Get file content to calculate word and character count
                int ss_idx = nm.files[i].ss_index;
                int word_count = 0;
                int char_count = 0;
                
                // Check if storage server is active
                if (ss_idx >= 0 && ss_idx < nm.server_count && nm.servers[ss_idx].active) {
                    // Unlock before connecting to avoid deadlock
                    pthread_mutex_unlock(&nm.lock);
                    
                    // Create a temporary socket to read file - use extern to access the real socket function
                    extern int socket(int, int, int);
                    int temp_fd = socket(AF_INET, SOCK_STREAM, 0);
                    
                    if (temp_fd >= 0) {
                        struct sockaddr_in ss_addr;
                        ss_addr.sin_family = AF_INET;
                        ss_addr.sin_port = htons(nm.servers[ss_idx].client_port);
                        inet_pton(AF_INET, nm.servers[ss_idx].ip, &ss_addr.sin_addr);
                        
                        // Set socket timeout
                        struct timeval timeout;
                        timeout.tv_sec = 2;  // 2 second timeout
                        timeout.tv_usec = 0;
                        setsockopt(temp_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                        
                        if (connect(temp_fd, (struct sockaddr *)&ss_addr, sizeof(ss_addr)) == 0) {
                            // Request file content
                            char cmd[BUFFER_SIZE];
                            sprintf(cmd, "READ %s\n", nm.files[i].filename);
                            send(temp_fd, cmd, strlen(cmd), 0);
                            
                            char content[BUFFER_SIZE * 4];
                            int n = recv(temp_fd, content, sizeof(content) - 1, 0);
                            
                            if (n > 0) {
                                content[n] = '\0';
                                
                                // Only count if not an error message
                                if (strncmp(content, "ERROR", 5) != 0) {
                                    // Calculate character count
                                    char_count = strlen(content);
                                    
                                    // Calculate word count
                                    int in_word = 0;
                                    for (int j = 0; j < char_count; j++) {
                                        if (content[j] == ' ' || content[j] == '\n' || content[j] == '\t' || content[j] == '.') {
                                            if (in_word) {
                                                word_count++;
                                                in_word = 0;
                                            }
                                        } else {
                                            in_word = 1;
                                        }
                                    }
                                    if (in_word) {
                                        word_count++;
                                    }
                                }
                            }
                        }
                        
                        close(temp_fd);
                    }
                    
                    // Re-lock
                    pthread_mutex_lock(&nm.lock);
                }
                
                // Format last access time
                struct tm *tm_info = localtime(&nm.files[i].last_accessed);
                char time_str[64];
                strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", tm_info);
                
                // Format the line with proper spacing
                char line[512];
                snprintf(line, sizeof(line), "| %-14s | %5d | %5d | %-19s | %-10s |\n",
                        nm.files[i].filename, word_count, char_count, time_str, nm.files[i].owner);
                strcat(response, line);
            } else {
                // Simple listing
                char line[MAX_PATH_LEN + 10];
                sprintf(line, "--> %s\n", nm.files[i].filename);
                strcat(response, line);
            }
        }
    }
    
    pthread_mutex_unlock(&nm.lock);
    
    if (show_details) {
        strcat(response, "------------------------------------------------------------------------------------\n");
    }
    
    if (strlen(response) == 0) {
        strcpy(response, "No files found.\n");
    }
    
    send(socket, response, strlen(response), 0);
    log_message("VIEW request from %s (flags: %s%s)", username, 
                show_all ? "-a" : "", show_details ? "-l" : "");
}
void send_ss_info(int sock, int file_idx) {
    if (file_idx < 0 || file_idx >= nm.file_count) {
        send_all(sock, "ERROR File not found\n", 21);
        return;
    }
    int ss_idx = nm.files[file_idx].ss_index;
    if (ss_idx < 0 || ss_idx >= nm.server_count || !nm.servers[ss_idx].active) {
        send_all(sock, "ERROR Storage server unavailable\n", 32);
        return;
    }
    char msg[128];
    snprintf(msg, sizeof(msg), "SS_INFO %s %d\n", nm.servers[ss_idx].ip, nm.servers[ss_idx].client_port);
    send_all(sock, msg, strlen(msg));
}

int has_read_access(int file_idx, const char *username) {
    if (file_idx < 0 || file_idx >= nm.file_count) return 0;
    if (strcmp(nm.files[file_idx].owner, username) == 0) return 1;
    for (int i = 0; i < nm.files[file_idx].read_count; i++)
        if (strcmp(nm.files[file_idx].read_users[i], username) == 0) return 1;
    for (int i = 0; i < nm.files[file_idx].write_count; i++)
        if (strcmp(nm.files[file_idx].write_users[i], username) == 0) return 1;
    return 0;
}

int has_write_access(int file_idx, const char *username) {
    if (file_idx < 0 || file_idx >= nm.file_count) return 0;
    if (strcmp(nm.files[file_idx].owner, username) == 0) return 1;
    for (int i = 0; i < nm.files[file_idx].write_count; i++)
        if (strcmp(nm.files[file_idx].write_users[i], username) == 0) return 1;
    return 0;
}

void handle_read_write_stream(int sock, char *buf) {
    char op[16], filename[MAX_PATH_LEN];
    if (sscanf(buf, "%15s %255s", op, filename) < 1) {
        send_all(sock, "ERROR Invalid command\n", 21);
        return;
    }
    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { send_all(sock, "ERROR Client not registered\n", 28); return; }
    char *username = nm.clients[client_idx].username;

    pthread_mutex_lock(&nm.lock);
    int file_idx = find_file(filename);
    if (file_idx == -1) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR File not found\n", 21);
        return;
    }
    if (strcmp(op, "WRITE") == 0) {
        if (!has_write_access(file_idx, username)) {
            pthread_mutex_unlock(&nm.lock);
            send_all(sock, "ERROR No write access\n", 22);
            return;
        }
    } else {
        if (!has_read_access(file_idx, username)) {
            pthread_mutex_unlock(&nm.lock);
            send_all(sock, "ERROR No read access\n", 21);
            return;
        }
    }
    nm.files[file_idx].last_accessed = time(NULL);
    pthread_mutex_unlock(&nm.lock);

    send_ss_info(sock, file_idx);
    log_message("%s request %s by %s", op, filename, username);
}

void handle_create(int sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "CREATE %255s", filename) != 1) {
        send_all(sock, "ERROR Invalid CREATE\n", 21);
        return;
    }
    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { send_all(sock, "ERROR Client not registered\n", 28); return; }
    char *username = nm.clients[client_idx].username;

    pthread_mutex_lock(&nm.lock);
    if (find_file(filename) != -1) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR File already exists\n", 26);
        return;
    }
    if (nm.server_count == 0) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR No storage servers\n", 24);
        return;
    }
    int ss_idx = 0;
    if (nm.servers[ss_idx].file_count >= MAX_FILES) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR SS full\n", 13);
        return;
    }
    int file_idx = nm.file_count++;
    strncpy(nm.files[file_idx].filename, filename, MAX_PATH_LEN-1);
    strncpy(nm.files[file_idx].owner, username, sizeof(nm.files[file_idx].owner)-1);
    nm.files[file_idx].ss_index = ss_idx;
    nm.files[file_idx].created = time(NULL);
    nm.files[file_idx].last_modified = time(NULL);
    nm.files[file_idx].last_accessed = time(NULL);
    nm.files[file_idx].size = 0;
    nm.files[file_idx].read_count = 0;
    nm.files[file_idx].write_count = 0;
    strncpy(nm.servers[ss_idx].files[nm.servers[ss_idx].file_count++], filename, MAX_PATH_LEN-1);
    pthread_mutex_unlock(&nm.lock);

    char cmd[BUFFER_SIZE];
    snprintf(cmd, sizeof(cmd), "CREATE %s\n", filename);
    if (send_all(nm.servers[ss_idx].socket, cmd, strlen(cmd)) <= 0) {
        send_all(sock, "ERROR SS unreachable\n", 20);
        return;
    }
    char tmp[128];
    int n = recv(nm.servers[ss_idx].socket, tmp, sizeof(tmp)-1, 0);
    if (n > 0) {
        tmp[n] = '\0';
        if (strstr(tmp, "SUCCESS")) send_all(sock, "File Created Successfully!\n", 27);
        else send_all(sock, tmp, strlen(tmp));
    } else {
        send_all(sock, "File Created (SS ack pending)\n", 30);
    }

    log_message("CREATE %s by %s -> SS[%d]", filename, username, ss_idx);
}

void handle_info(int sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "INFO %255s", filename) != 1) {
        send_all(sock, "ERROR Invalid INFO\n", 20);
        return;
    }
    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { send_all(sock, "ERROR Client not registered\n", 28); return; }
    char *username = nm.clients[client_idx].username;

    pthread_mutex_lock(&nm.lock);
    int file_idx = find_file(filename);
    if (file_idx == -1) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR File not found\n", 21);
        return;
    }
    
    if (!has_read_access(file_idx, username)) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR No read access\n", 21);
        return;
    }

    int file_size = 0;
    int ss_idx = nm.files[file_idx].ss_index;
    
    // Use the new helper function logic to fetch file content
    char *content = NULL;
    if (ss_idx >= 0 && ss_idx < nm.server_count && nm.servers[ss_idx].active) {
        // Unlock, fetch content (which re-locks), then unlock again for final unlock at the end
        content = fetch_file_content_for_exec(ss_idx, filename);
        if (content && strncmp(content, "ERROR", 5) != 0) {
             file_size = strlen(content);
        }
        free(content);
    }
    // nm.lock is held here after fetch_file_content_for_exec call
    
    char resp[BUFFER_SIZE];
    struct tm tm;
    char created_s[64], mod_s[64], acc_s[64];
    localtime_r(&nm.files[file_idx].created, &tm); 
    strftime(created_s, sizeof(created_s), "%Y-%m-%d %H:%M", &tm);
    localtime_r(&nm.files[file_idx].last_modified, &tm); 
    strftime(mod_s, sizeof(mod_s), "%Y-%m-%d %H:%M", &tm);
    localtime_r(&nm.files[file_idx].last_accessed, &tm); 
    strftime(acc_s, sizeof(acc_s), "%Y-%m-%d %H:%M", &tm);

    snprintf(resp, sizeof(resp),
             "--> File: %s\n--> Owner: %s\n--> Created: %s\n--> Last Modified: %s\n--> Last Accessed: %s\n--> Size: %d bytes\n",
             nm.files[file_idx].filename, nm.files[file_idx].owner, 
             created_s, mod_s, acc_s, file_size);
    
    char access_line[512];
    snprintf(access_line, sizeof(access_line), "--> Access: %s (RW)", nm.files[file_idx].owner);
    for (int i = 0; i < nm.files[file_idx].write_count; i++) {
        strncat(access_line, ", ", sizeof(access_line) - strlen(access_line) - 1);
        strncat(access_line, nm.files[file_idx].write_users[i], sizeof(access_line) - strlen(access_line) - 1);
        strncat(access_line, " (RW)", sizeof(access_line) - strlen(access_line) - 1);
    }
    for (int i = 0; i < nm.files[file_idx].read_count; i++) {
        strncat(access_line, ", ", sizeof(access_line) - strlen(access_line) - 1);
        strncat(access_line, nm.files[file_idx].read_users[i], sizeof(access_line) - strlen(access_line) - 1);
        strncat(access_line, " (R)", sizeof(access_line) - strlen(access_line) - 1);
    }
    strncat(resp, access_line, sizeof(resp) - strlen(resp) - 1);
    strncat(resp, "\n", sizeof(resp) - strlen(resp) - 1);

    pthread_mutex_unlock(&nm.lock);

    send_all(sock, resp, strlen(resp));
    log_message("INFO %s requested", filename);
}

void handle_delete(int sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "DELETE %255s", filename) != 1) {
        send_all(sock, "ERROR Invalid DELETE\n", 22);
        return;
    }
    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { send_all(sock, "ERROR Client not registered\n", 28); return; }
    char *username = nm.clients[client_idx].username;

    pthread_mutex_lock(&nm.lock);
    int file_idx = find_file(filename);
    if (file_idx == -1) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR File not found\n", 21);
        return;
    }
    if (strcmp(nm.files[file_idx].owner, username) != 0) {
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "ERROR Only owner can delete\n", 28);
        return;
    }
    int ss_idx = nm.files[file_idx].ss_index;

    for (int i = file_idx; i < nm.file_count - 1; i++) nm.files[i] = nm.files[i+1];
    nm.file_count--;
    for (int i = 0; i < nm.servers[ss_idx].file_count; i++) {
        if (strcmp(nm.servers[ss_idx].files[i], filename) == 0) {
            for (int j = i; j < nm.servers[ss_idx].file_count - 1; j++) {
                strncpy(nm.servers[ss_idx].files[j], nm.servers[ss_idx].files[j+1], MAX_PATH_LEN-1);
            }
            nm.servers[ss_idx].file_count--;
            break;
        }
    }
    pthread_mutex_unlock(&nm.lock);

    char cmd[BUFFER_SIZE];
    snprintf(cmd, sizeof(cmd), "DELETE %s\n", filename);
    send_all(nm.servers[ss_idx].socket, cmd, strlen(cmd));

    char tmp[128];
    int n = recv(nm.servers[ss_idx].socket, tmp, sizeof(tmp)-1, 0);
    if (n > 0) tmp[n] = '\0';

    char resp[128];
    snprintf(resp, sizeof(resp), "File '%s' deleted successfully!\n", filename);
    send_all(sock, resp, strlen(resp));
    log_message("DELETE %s by %s", filename, username);
}

void handle_list_users(int sock) {
    char resp[BUFFER_SIZE];
    resp[0] = '\0';
    pthread_mutex_lock(&nm.lock);
    for (int i = 0; i < nm.client_count; i++) {
        if (nm.clients[i].active) {
            strncat(resp, "--> ", sizeof(resp) - strlen(resp) - 1);
            strncat(resp, nm.clients[i].username, sizeof(resp) - strlen(resp) - 1);
            strncat(resp, "\n", sizeof(resp) - strlen(resp) - 1);
        }
    }
    pthread_mutex_unlock(&nm.lock);
    if (strlen(resp) == 0) strncpy(resp, "No users\n", sizeof(resp)-1);
    send_all(sock, resp, strlen(resp));
    log_message("LIST users");
}

void handle_access_control(int sock, char *buf) {
    char op[32];
    if (sscanf(buf, "%31s", op) != 1) { send_all(sock, "ERROR Invalid access\n", 21); return; }

    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { send_all(sock, "ERROR Client not registered\n", 28); return; }
    char *username = nm.clients[client_idx].username;

    if (strcmp(op, "ADDACCESS") == 0) {
        char flag[8], file[MAX_PATH_LEN], target[64];
        if (sscanf(buf, "ADDACCESS %7s %255s %63s", flag, file, target) != 3) {
            send_all(sock, "ERROR Invalid ADDACCESS\n", 24); return;
        }
        pthread_mutex_lock(&nm.lock);
        int file_idx = find_file(file);
        if (file_idx == -1) { pthread_mutex_unlock(&nm.lock); send_all(sock, "ERROR File not found\n", 21); return; }
        if (strcmp(nm.files[file_idx].owner, username) != 0) { pthread_mutex_unlock(&nm.lock); send_all(sock, "ERROR Only owner\n", 17); return; }
        if (strcmp(flag, "-W") == 0) {
            for (int i = 0; i < nm.files[file_idx].read_count; i++) {
                if (strcmp(nm.files[file_idx].read_users[i], target) == 0) {
                    for (int j = i; j < nm.files[file_idx].read_count - 1; j++)
                        strncpy(nm.files[file_idx].read_users[j], nm.files[file_idx].read_users[j+1], 63);
                    nm.files[file_idx].read_count--;
                    break;
                }
            }
            int found = 0;
            for (int i = 0; i < nm.files[file_idx].write_count; i++) if (strcmp(nm.files[file_idx].write_users[i], target) == 0) { found = 1; break; }
            if (!found && nm.files[file_idx].write_count < MAX_USERS) {
                strncpy(nm.files[file_idx].write_users[nm.files[file_idx].write_count++], target, 63);
            }
        } else {
            int found = 0;
            for (int i = 0; i < nm.files[file_idx].read_count; i++) if (strcmp(nm.files[file_idx].read_users[i], target) == 0) { found = 1; break; }
            if (!found && nm.files[file_idx].read_count < MAX_USERS) {
                strncpy(nm.files[file_idx].read_users[nm.files[file_idx].read_count++], target, 63);
            }
        }
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "Access granted successfully!\n", 29);
        log_message("ADDACCESS by %s on %s for %s %s", username, file, target, flag);
    } else if (strcmp(op, "REMACCESS") == 0) {
        char file[MAX_PATH_LEN], target[64];
        if (sscanf(buf, "REMACCESS %255s %63s", file, target) != 2) { send_all(sock, "ERROR Invalid REMACCESS\n", 23); return; }
        pthread_mutex_lock(&nm.lock);
        int file_idx = find_file(file);
        if (file_idx == -1) { pthread_mutex_unlock(&nm.lock); send_all(sock, "ERROR File not found\n", 21); return; }
        if (strcmp(nm.files[file_idx].owner, username) != 0) { pthread_mutex_unlock(&nm.lock); send_all(sock, "ERROR Only owner\n", 17); return; }
        for (int i = 0; i < nm.files[file_idx].read_count; i++) {
            if (strcmp(nm.files[file_idx].read_users[i], target) == 0) {
                for (int j = i; j < nm.files[file_idx].read_count - 1; j++) strncpy(nm.files[file_idx].read_users[j], nm.files[file_idx].read_users[j+1], 63);
                nm.files[file_idx].read_count--;
                break;
            }
        }
        for (int i = 0; i < nm.files[file_idx].write_count; i++) {
            if (strcmp(nm.files[file_idx].write_users[i], target) == 0) {
                for (int j = i; j < nm.files[file_idx].write_count - 1; j++) strncpy(nm.files[file_idx].write_users[j], nm.files[file_idx].write_users[j+1], 63);
                nm.files[file_idx].write_count--;
                break;
            }
        }
        pthread_mutex_unlock(&nm.lock);
        send_all(sock, "Access removed successfully!\n", 29);
        log_message("REMACCESS by %s on %s for %s", username, file, target);
    } else {
        send_all(sock, "ERROR Unknown access op\n", 23);
    }
}

// =========================================================================
//  SECURE EXECUTE FUNCTION
// =========================================================================

void handle_exec(int sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "EXEC %255s", filename) != 1) { 
        send_all(sock, "ERROR Invalid EXEC\n", 20); 
        return; 
    }
    int client_idx = find_client_by_socket(sock);
    if (client_idx < 0) { 
        send_all(sock, "ERROR Client not registered\n", 28); 
        return; 
    }
    char *username = nm.clients[client_idx].username;

    pthread_mutex_lock(&nm.lock);
    int file_idx = find_file(filename);
    if (file_idx == -1) { 
        pthread_mutex_unlock(&nm.lock); 
        send_all(sock, "ERROR File not found\n", 21); 
        return; 
    }
    // Execution requires read permission
    if (!has_read_access(file_idx, username)) { 
        pthread_mutex_unlock(&nm.lock); 
        send_all(sock, "ERROR No read access\n", 21); 
        return; 
    }
    int ss_idx = nm.files[file_idx].ss_index;
    
    // 1. Fetch file content (uses helper and unlocks/re-locks)
    // NOTE: nm.lock is acquired after this call.
    char *file_content = fetch_file_content_for_exec(ss_idx, filename);
    
    // Check for errors during file retrieval
    if (strncmp(file_content, "ERROR", 5) == 0) {
        send_all(sock, file_content, strlen(file_content));
        free(file_content);
        pthread_mutex_unlock(&nm.lock); // Must unlock the re-acquired lock
        return;
    }
    
    // nm.lock is held here.

    // 2. Write content to a temporary, secure script file
    char tmp_path[MAX_PATH_LEN];
    // Use the process ID and thread ID for a unique path
    snprintf(tmp_path, sizeof(tmp_path), "/tmp/langos_exec_%d_%lu.sh", getpid(), (unsigned long)pthread_self()); 
    
    FILE *fptemp = fopen(tmp_path, "w");
    if (!fptemp) {
        free(file_content);
        pthread_mutex_unlock(&nm.lock); 
        send_all(sock, "ERROR Server failed to create temp script\n", 42);
        return;
    }
    // Add a shell interpreter line and the content
    fprintf(fptemp, "#!/bin/bash\n%s", file_content); 
    fclose(fptemp);
    free(file_content); // Done with content
    
    // Make the script executable
    if (chmod(tmp_path, 0700) != 0) {
        log_message("ERROR: Failed to change permissions on %s: %s", tmp_path, strerror(errno));
        unlink(tmp_path);
        pthread_mutex_unlock(&nm.lock); 
        send_all(sock, "ERROR Server failed to set executable permissions\n", 50);
        return;
    }

    // 3. Execute the script using popen and capture output
    char cmd[MAX_PATH_LEN + 10];
    snprintf(cmd, sizeof(cmd), "%s 2>&1", tmp_path); // Redirect stderr to stdout

    // Temporarily release the lock before calling popen, as popen can block
    pthread_mutex_unlock(&nm.lock); 

    FILE *pipe = popen(cmd, "r");
    if (!pipe) { 
        unlink(tmp_path);
        send_all(sock, "ERROR Execution failed to start popen\n", 38); 
        return; 
    }

    // 4. Send output to client in requested format
    send_all(sock, "Running diagnostics...--> ", 26); 
    
    char line[BUFFER_SIZE];
    while (fgets(line, sizeof(line), pipe) != NULL) {
        send_all(sock, line, strlen(line));
    }
    
    pclose(pipe);
    unlink(tmp_path); // Clean up the temporary file

    // 5. Send final footer
    send_all(sock, "Done!\n", 6);
    
    log_message("EXEC %s by %s", filename, username);
}

// =========================================================================

void *handle_connection(void *arg) {
    int sock = *(int *)arg;
    free(arg);
    char buf[BUFFER_SIZE];

    while (1) {
        memset(buf, 0, sizeof(buf));
        int n = recv(sock, buf, sizeof(buf)-1, 0);
        if (n <= 0) {
            int cidx = find_client_by_socket(sock);
            if (cidx >= 0) {
                nm.clients[cidx].active = 0;
                log_message("Client disconnected: %s", nm.clients[cidx].username);
            } else {
                for (int i = 0; i < nm.server_count; i++) {
                    if (nm.servers[i].socket == sock) {
                        nm.servers[i].active = 0;
                        log_message("Storage server disconnected: %s:%d", nm.servers[i].ip, nm.servers[i].client_port);
                        break;
                    }
                }
            }
            close(sock);
            break;
        }
        buf[n] = '\0';
        trim_nl(buf);

        if (strncmp(buf, "REGISTER_SS", 11) == 0) handle_register_ss(sock, buf);
        else if (strncmp(buf, "REGISTER_CLIENT", 15) == 0) handle_register_client(sock, buf);
        else if (strncmp(buf, "VIEW", 4) == 0) handle_view(sock, buf);
        else if (strncmp(buf, "CREATE", 6) == 0) handle_create(sock, buf);
        else if (strncmp(buf, "READ", 4) == 0 || strncmp(buf, "WRITE", 5) == 0 ||
                 strncmp(buf, "STREAM", 6) == 0 || strncmp(buf, "UNDO", 4) == 0) handle_read_write_stream(sock, buf);
        else if (strncmp(buf, "INFO", 4) == 0) handle_info(sock, buf);
        else if (strncmp(buf, "DELETE", 6) == 0) handle_delete(sock, buf);
        else if (strncmp(buf, "LIST", 4) == 0) handle_list_users(sock);
        else if (strncmp(buf, "ADDACCESS", 9) == 0 || strncmp(buf, "REMACCESS", 9) == 0) handle_access_control(sock, buf);
        else if (strncmp(buf, "EXEC", 4) == 0) handle_exec(sock, buf);
        else {
            send_all(sock, "ERROR Unknown command\n", 22);
        }
    }
    return NULL;
}

int main(int argc, char *argv[]) {
    int port = DEFAULT_PORT;
    if (argc >= 2) port = atoi(argv[1]);

    memset(&nm, 0, sizeof(nm));
    pthread_mutex_init(&nm.lock, NULL);

    log_file = fopen("nameserver.log", "a");

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); return 1; }
    int opt = 1; setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(server_fd, 50) < 0) { perror("listen"); return 1; }

    printf("Name Server running on port %d\n", port);
    log_message("Name Server starting on port %d", port);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int *new_sock = malloc(sizeof(int));
        *new_sock = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);

        if (*new_sock < 0) {
            perror("accept");
            free(new_sock);
            continue;
        }

        pthread_t tid;
        if (pthread_create(&tid, NULL, handle_connection, new_sock) != 0) {
            perror("pthread_create");
            close(*new_sock);
            free(new_sock);
        } else {
            pthread_detach(tid);
        }
    }

    if (log_file) fclose(log_file);
    return 0;
}