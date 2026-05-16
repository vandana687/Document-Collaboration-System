// storage_server.c
// Storage Server for LangOS project
// Compile: gcc -g -O1 -fsanitize=address,undefined -pthread storage_server.c -o storage_server
// Run: ./storage_server <nm_ip> <nm_port> <client_port>

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <stdarg.h>

#define BUFFER_SIZE 8192
#define MAX_FILES 1000
#define MAX_PATH_LEN 256
#define MAX_SENTENCES 2000
#define STORAGE_DIR "./storage"

typedef struct {
    char filename[MAX_PATH_LEN];
    char *backup; // one-level undo backup (heap allocated)
    int has_backup;
    pthread_mutex_t lock; // protects this FileInfo
    int sentence_locks[MAX_SENTENCES]; // 0 = free, 1 = locked
} FileInfo;

typedef struct {
    FileInfo files[MAX_FILES];
    int file_count;
    pthread_mutex_t global_lock;
    char nm_ip[64];
    int nm_port;
    int client_port;
    int nm_socket;
} StorageServer;

StorageServer ss;
FILE *log_file = NULL;

/* safe log */
void log_message(const char *format, ...) {
    if (!log_file) return;
    time_t now;
    char timestamp[64];
    time(&now);
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", localtime(&now));

    va_list args;
    va_start(args, format);
    va_list copy;
    va_copy(copy, args);

    fprintf(log_file, "[%s] ", timestamp);
    vfprintf(log_file, format, args);
    fprintf(log_file, "\n");
    fflush(log_file);

    printf("[%s] ", timestamp);
    vfprintf(stdout, format, copy);
    printf("\n");

    va_end(copy);
    va_end(args);
}

/* send_all */
ssize_t send_all(int sock, const void *buf, size_t len) {
    size_t sent = 0;
    const char *p = buf;
    while (sent < len) {
        ssize_t s = send(sock, p + sent, len - sent, 0);
        if (s <= 0) return s;
        sent += s;
    }
    return sent;
}

/* helper: get path */
void get_file_path(const char *filename, char *path, size_t pathlen) {
    snprintf(path, pathlen, "%s/%s", STORAGE_DIR, filename);
    path[pathlen-1] = '\0';
}

/* find file index by name */
int find_file_info(const char *filename) {
    for (int i = 0; i < ss.file_count; i++) {
        if (strcmp(ss.files[i].filename, filename) == 0) return i;
    }
    return -1;
}

/* safe trim newline */
void trim_nl(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == '\n' || s[n-1] == '\r')) s[--n] = '\0';
}

/* is delimiter */
int is_sentence_delim(char c) { return c == '.' || c == '!' || c == '?'; }

/* parse sentences into heap-allocated array of strings; returns count in *count */
char **parse_sentences_alloc(const char *content, int *count) {
    *count = 0;
    if (!content) return NULL;
    
    size_t len = strlen(content);
    if (len == 0) return calloc(MAX_SENTENCES, sizeof(char*));
    
    char **arr = calloc(MAX_SENTENCES, sizeof(char*));
    if (!arr) return NULL;

    int start = 0;
    int i = 0;
    
    while (i < (int)len && *count < MAX_SENTENCES) {
        if (is_sentence_delim(content[i])) {
            // Found delimiter - include it in the sentence
            int slen = i - start + 1;  // +1 to include the delimiter
            if (slen < 1) { 
                i++; 
                start = i; 
                continue; 
            }
            
            char *s = malloc(slen + 1);
            if (!s) break;
            
            memcpy(s, content + start, slen);
            s[slen] = '\0';
            
            // Trim leading spaces only
            int p = 0;
            while (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r') p++;
            if (p > 0) memmove(s, s + p, strlen(s + p) + 1);
            
            // Only add if not empty after trimming
            if (strlen(s) > 0) {
                arr[*count] = s;
                (*count)++;
            } else {
                free(s);
            }
            
            i++;
            // Skip spaces/newlines after delimiter
            while (i < (int)len && (content[i] == ' ' || content[i] == '\t' || content[i] == '\n' || content[i] == '\r')) i++;
            start = i;
        } else {
            i++;
        }
    }
    
    // Handle remaining text (text without delimiter at end)
    if (start < (int)len && *count < MAX_SENTENCES) {
        int slen = len - start;
        char *s = malloc(slen + 1);
        if (s) {
            memcpy(s, content + start, slen);
            s[slen] = '\0';
            
            // Trim leading spaces
            int p = 0; 
            while (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r') p++;
            if (p > 0) memmove(s, s + p, strlen(s + p) + 1);
            
            // Only add if not empty after trimming
            if (strlen(s) > 0) {
                arr[*count] = s;
                (*count)++;
            } else {
                free(s);
            }
        }
    }
    
    return arr;
}
/* free parsed sentences */
void free_sentences(char **arr, int count) {
    if (!arr) return;
    for (int i = 0; i < count; i++) if (arr[i]) free(arr[i]);
    free(arr);
}

/* parse words (simple split by spaces/tabs/newline) into a heap-allocated array */
char **parse_words_alloc(const char *sentence, int *word_count) {
    *word_count = 0;
    if (!sentence) return NULL;
    char *tmp = strdup(sentence);
    if (!tmp) return NULL;
    char **words = calloc(512, sizeof(char*));
    if (!words) { free(tmp); return NULL; }
    char *save;
    char *tok = strtok_r(tmp, " \t\n\r", &save);
    while (tok && *word_count < 512) {
        words[*word_count] = strdup(tok);
        if (!words[*word_count]) break;
        (*word_count)++;
        tok = strtok_r(NULL, " \t\n\r", &save);
    }
    free(tmp);
    return words;
}
void free_words(char **words, int cnt) { if (!words) return; for (int i=0;i<cnt;i++) free(words[i]); free(words); }

/* write file content atomically (atomic via temporary file then rename) */
int atomic_write_file(const char *filepath, const char *content) {
    char tmp_path[MAX_PATH_LEN];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", filepath, (int)getpid());
    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return -1;
    if (fputs(content, fp) == EOF) { fclose(fp); unlink(tmp_path); return -1; }
    fclose(fp);
    if (rename(tmp_path, filepath) != 0) { unlink(tmp_path); return -1; }
    return 0;
}

/* handle CREATE command from NM or client control connection */
void handle_create_cmd(int ctrl_sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "CREATE %255s", filename) != 1) {
        send_all(ctrl_sock, "ERROR Invalid CREATE\n", 21); return;
    }
    char filepath[MAX_PATH_LEN];
    get_file_path(filename, filepath, sizeof(filepath));
    FILE *fp = fopen(filepath, "w");
    if (!fp) { send_all(ctrl_sock, "ERROR Could not create\n", 23); return; }
    fclose(fp);

    // register in local table
    pthread_mutex_lock(&ss.global_lock);
    if (ss.file_count < MAX_FILES) {
        int idx = ss.file_count++;
        strncpy(ss.files[idx].filename, filename, MAX_PATH_LEN-1);
        ss.files[idx].backup = NULL;
        ss.files[idx].has_backup = 0;
        pthread_mutex_init(&ss.files[idx].lock, NULL);
        memset(ss.files[idx].sentence_locks, 0, sizeof(ss.files[idx].sentence_locks));
    }
    pthread_mutex_unlock(&ss.global_lock);

    send_all(ctrl_sock, "SUCCESS\n", 8);
    log_message("Created file %s", filename);
}

/* handle READ command: send entire file content */
void handle_read_cmd(int ctrl_sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "READ %255s", filename) != 1) { send_all(ctrl_sock, "ERROR Invalid READ\n", 19); return; }
    char filepath[MAX_PATH_LEN];
    get_file_path(filename, filepath, sizeof(filepath));
    FILE *fp = fopen(filepath, "r");
    if (!fp) { send_all(ctrl_sock, "ERROR File not found\n", 21); return; }
    // read file
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz < 0) fsz = 0;
    if (fsz > BUFFER_SIZE * 8) fsz = BUFFER_SIZE * 8;
    char *bufcont = malloc(fsz + 1);
    if (!bufcont) { fclose(fp); send_all(ctrl_sock, "ERROR mem\n", 10); return; }
    size_t r = fread(bufcont, 1, fsz, fp);
    bufcont[r] = '\0';
    fclose(fp);

    send_all(ctrl_sock, bufcont, strlen(bufcont));
    free(bufcont);
    log_message("READ %s (sent %zu bytes)", filename, (size_t)r);
}

/* handle STREAM: send words one by one */
void handle_stream_cmd(int ctrl_sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "STREAM %255s", filename) != 1) { send_all(ctrl_sock, "ERROR Invalid STREAM\n", 22); return; }
    char filepath[MAX_PATH_LEN];
    get_file_path(filename, filepath, sizeof(filepath));
    FILE *fp = fopen(filepath, "r");
    if (!fp) { send_all(ctrl_sock, "ERROR File not found\n", 21); return; }
    // read entire content into heap (safe size)
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz < 0) fsz = 0;
    if (fsz > BUFFER_SIZE * 8) fsz = BUFFER_SIZE * 8;
    char *content = malloc(fsz + 1);
    if (!content) { fclose(fp); send_all(ctrl_sock, "ERROR mem\n", 10); return; }
    size_t nread = fread(content, 1, fsz, fp);
    content[nread] = '\0';
    fclose(fp);

    // split by whitespace
    char *p = content;
    while (*p) {
        while (*p && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')) p++;
        if (!*p) break;
        char word[512]; int wi = 0;
        while (*p && *p != ' ' && *p != '\n' && *p != '\t' && *p != '\r' && wi < (int)sizeof(word)-1) word[wi++] = *p++;
        word[wi] = '\0';
        send_all(ctrl_sock, word, strlen(word));
        // small separator - SS sends words as raw packets, client expects exact word packets
        usleep(100000); // 0.1s
    }
    send_all(ctrl_sock, "STREAM_END", 10);
    free(content);
    log_message("STREAM sent for %s", filename);
}

/* handle UNDO: restore backup if present */
void handle_undo_cmd(int ctrl_sock, char *buf) {
    char filename[MAX_PATH_LEN];
    if (sscanf(buf, "UNDO %255s", filename) != 1) { send_all(ctrl_sock, "ERROR Invalid UNDO\n", 20); return; }
    pthread_mutex_lock(&ss.global_lock);
    int idx = find_file_info(filename);
    if (idx == -1) { pthread_mutex_unlock(&ss.global_lock); send_all(ctrl_sock, "ERROR File not found\n", 21); return; }
    pthread_mutex_lock(&ss.files[idx].lock);
    if (!ss.files[idx].has_backup || !ss.files[idx].backup) {
        pthread_mutex_unlock(&ss.files[idx].lock);
        pthread_mutex_unlock(&ss.global_lock);
        send_all(ctrl_sock, "ERROR No changes to undo\n", 24);
        return;
    }
    // write backup content to disk
    char filepath[MAX_PATH_LEN];
    get_file_path(filename, filepath, sizeof(filepath));
    int w = atomic_write_file(filepath, ss.files[idx].backup);
    if (w == 0) {
        free(ss.files[idx].backup);
        ss.files[idx].backup = NULL;
        ss.files[idx].has_backup = 0;
        send_all(ctrl_sock, "Undo Successful!\n", 17);
        log_message("UNDO %s", filename);
    } else {
        send_all(ctrl_sock, "ERROR Undo failed\n", 18);
    }
    pthread_mutex_unlock(&ss.files[idx].lock);
    pthread_mutex_unlock(&ss.global_lock);
}

// ----------------------------------------------------------------------
// THE CORRECTED WRITE HANDLER: Parses the sentence_num correctly
// ----------------------------------------------------------------------
void handle_write_cmd(int ctrl_sock, char *buf) {
    char filename[MAX_PATH_LEN];
    int sentence_num = -1;
    
    // BUG FIX: Correctly parse the sentence number from the client command
    if (sscanf(buf, "WRITE %255s %d", filename, &sentence_num) != 2) {
        send_all(ctrl_sock, "ERROR Invalid WRITE format or missing sentence index\n", 53); 
        return;
    }
    
    if (sentence_num < 0 || sentence_num >= MAX_SENTENCES) { 
        send_all(ctrl_sock, "ERROR Sentence index out of range\n", 35); 
        return; 
    }

    // Find file and acquire lock
    pthread_mutex_lock(&ss.global_lock);
    int fi = find_file_info(filename);
    if (fi == -1) { 
        pthread_mutex_unlock(&ss.global_lock); 
        send_all(ctrl_sock, "ERROR File not found\n", 21); 
        return; 
    }
    
    pthread_mutex_lock(&ss.files[fi].lock);
    // Check if the specific sentence index is locked
    if (ss.files[fi].sentence_locks[sentence_num]) {
        pthread_mutex_unlock(&ss.files[fi].lock);
        pthread_mutex_unlock(&ss.global_lock);
        send_all(ctrl_sock, "ERROR Sentence is locked\n", 25);
        return;
    }
    ss.files[fi].sentence_locks[sentence_num] = 1; // Acquire lock for the specific sentence
    
    // Read current file content for backup
    char filepath[MAX_PATH_LEN];
    get_file_path(filename, filepath, sizeof(filepath));
    FILE *fp = fopen(filepath, "r");
    char *content = NULL;
    
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long fsz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (fsz > BUFFER_SIZE * 8) fsz = BUFFER_SIZE * 8;
        if (fsz > 0) {
            content = malloc(fsz + 1);
            if (content) {
                size_t nread = fread(content, 1, fsz, fp);
                content[nread] = '\0';
            }
        }
        fclose(fp);
    }
    
    if (!content) {
        content = strdup("");
    }
    
    // Store backup
    if (ss.files[fi].has_backup && ss.files[fi].backup) {
        free(ss.files[fi].backup);
    }
    ss.files[fi].backup = strdup(content);
    ss.files[fi].has_backup = 1;

    pthread_mutex_unlock(&ss.files[fi].lock);
    pthread_mutex_unlock(&ss.global_lock);

    // Parse sentences
    int sentence_count = 0;
    char **sentences = parse_sentences_alloc(content, &sentence_count);
    if (!sentences) { 
        free(content); 
        pthread_mutex_lock(&ss.files[fi].lock);
        ss.files[fi].sentence_locks[sentence_num] = 0;
        pthread_mutex_unlock(&ss.files[fi].lock);
        send_all(ctrl_sock, "ERROR Memory failed\n", 20); 
        return; 
    }
    
    // Validate sentence number - allow creating new sentence at the end only
    if (sentence_num > sentence_count) {
        // Can't skip sentences
        free_sentences(sentences, sentence_count);
        free(content);
        pthread_mutex_lock(&ss.files[fi].lock);
        ss.files[fi].sentence_locks[sentence_num] = 0;
        pthread_mutex_unlock(&ss.files[fi].lock);
        
        char err_msg[128];
        snprintf(err_msg, sizeof(err_msg), 
                 "ERROR Sentence index out of range (have %d sentences, requested %d)\n", 
                 sentence_count, sentence_num);
        send_all(ctrl_sock, err_msg, strlen(err_msg));
        log_message("ERROR: sentence_num=%d out of range (count=%d)", sentence_num, sentence_count);
        return;
    }

    // If sentence_num == sentence_count, create a new sentence
    if (sentence_num == sentence_count) {
        sentences[sentence_num] = strdup("");
        sentence_count++;
        log_message("Creating new sentence %d", sentence_num);
    }

    send_all(ctrl_sock, "LOCK_ACQUIRED\n", 14);
    log_message("Lock acquired for %s sentence %d", filename, sentence_num);

    // Process update commands
    char line[BUFFER_SIZE];
    while (1) {
        memset(line, 0, sizeof(line));
        int n = recv(ctrl_sock, line, sizeof(line)-1, 0);
        
        if (n <= 0) {
            log_message("Client disconnected during WRITE");
            break;
        }
        
        line[n] = '\0';
        trim_nl(line);
        
        if (strcmp(line, "ETIRW") == 0) {
            log_message("ETIRW received for %s", filename);
            break;
        }
        
        // Parse "<word_idx> <new_content...>"
        char *space = strchr(line, ' ');
        if (!space) { 
            send_all(ctrl_sock, "ERROR Invalid update format\n", 28); 
            continue; 
        }
        
        *space = '\0';
        int word_idx = atoi(line);
        char *new_content = space + 1;

        // Get current sentence and parse words
        char *target_sentence = sentences[sentence_num];
        int word_count = 0;
        char **words = parse_words_alloc(target_sentence, &word_count);
        
        if (!words) {
            send_all(ctrl_sock, "ERROR Memory allocation failed\n", 31);
            continue;
        }

        // Build new sentence
        char new_sentence[BUFFER_SIZE];
        memset(new_sentence, 0, sizeof(new_sentence));
        
        // Handle word indexing
        if (word_idx == 0) {
            // word_idx = 0: PREPEND new_content before all existing words
            strncat(new_sentence, new_content, sizeof(new_sentence) - strlen(new_sentence) - 1);
            
            if (word_count > 0 && strlen(new_sentence) > 0) {
                strncat(new_sentence, " ", sizeof(new_sentence) - strlen(new_sentence) - 1);
            }
            
            for (int w = 0; w < word_count; w++) {
                strncat(new_sentence, words[w], sizeof(new_sentence) - strlen(new_sentence) - 1);
                if (w < word_count - 1) {
                    strncat(new_sentence, " ", sizeof(new_sentence) - strlen(new_sentence) - 1);
                }
            }
            
        } else if (word_idx > word_count + 1) {
            // Invalid: can't skip words
            free_words(words, word_count);
            send_all(ctrl_sock, "ERROR Word index out of range\n", 30);
            continue;
            
        } else {
            // word_idx 1 to N: REPLACE or APPEND
            int idx0 = word_idx - 1; // Convert to 0-based index
            
            if (word_count == 0) {
                // Empty sentence: just set the new content as first word
                strncat(new_sentence, new_content, sizeof(new_sentence) - 1);
                
            } else if (idx0 < word_count) {
                // REPLACE word at position idx0
                for (int w = 0; w < word_count; w++) {
                    if (w > 0) {
                        strncat(new_sentence, " ", sizeof(new_sentence) - strlen(new_sentence) - 1);
                    }
                    
                    if (w == idx0) {
                        strncat(new_sentence, new_content, sizeof(new_sentence) - strlen(new_sentence) - 1);
                    } else {
                        strncat(new_sentence, words[w], sizeof(new_sentence) - strlen(new_sentence) - 1);
                    }
                }
                
            } else if (idx0 == word_count) {
                // APPEND: add after all existing words
                for (int w = 0; w < word_count; w++) {
                    strncat(new_sentence, words[w], sizeof(new_sentence) - strlen(new_sentence) - 1);
                    strncat(new_sentence, " ", sizeof(new_sentence) - strlen(new_sentence) - 1);
                }
                strncat(new_sentence, new_content, sizeof(new_sentence) - strlen(new_sentence) - 1);
            }
        }
        
        free_words(words, word_count);

        // Check if new_content contains sentence delimiter
        int has_delim = 0;
        for (char *p = new_content; *p; p++) {
            if (is_sentence_delim(*p)) { 
                has_delim = 1; 
                break; 
            }
        }

        if (has_delim) {
            // Split into multiple sentences
            int temp_cnt = 0;
            char **temp = parse_sentences_alloc(new_sentence, &temp_cnt);
            
            if (temp_cnt > 0) {
                // Replace current sentence with first part
                free(sentences[sentence_num]);
                sentences[sentence_num] = strdup(temp[0]);
                
                // Insert remaining sentences AFTER sentence_num
                int add = temp_cnt - 1;
                if (sentence_count + add >= MAX_SENTENCES) {
                    free_sentences(temp, temp_cnt);
                    send_all(ctrl_sock, "ERROR Too many sentences\n", 25);
                    continue;
                }
                
                if (add > 0) {
                    // Shift existing sentences down to make room
                    if (sentence_count > sentence_num + 1) {
                        for (int j = sentence_count - 1; j > sentence_num; j--) {
                            sentences[j + add] = sentences[j];
                        }
                    }
                    
                    // Insert new sentences
                    for (int t = 1; t < temp_cnt; t++) {
                        sentences[sentence_num + t] = strdup(temp[t]);
                    }
                    
                    sentence_count += add;
                }
            }
            
            free_sentences(temp, temp_cnt);
            
        } else {
            // No delimiter: just update current sentence
            free(sentences[sentence_num]);
            sentences[sentence_num] = strdup(new_sentence);
        }
        
        send_all(ctrl_sock, "OK\n", 3);
    } // end update loop

    // Rebuild final content from all sentences
    size_t total_len = 0;
    for (int i = 0; i < sentence_count; i++) {
        if (sentences[i]) {
            // +1 for the space that will be inserted between sentences
            total_len += strlen(sentences[i]) + 1; 
        }
    }
    
    char *final = malloc(total_len + 10); // Extra space for safety
    if (!final) {
        send_all(ctrl_sock, "ERROR Memory allocation failed\n", 31);
    } else {
        final[0] = '\0';
        
        for (int i = 0; i < sentence_count; i++) {
            if (!sentences[i] || strlen(sentences[i]) == 0) {
                continue;
            }
            
            // Add a space ONLY if it's not the first sentence
            if (strlen(final) > 0) {
                strncat(final, " ", total_len - strlen(final));
            }
            strncat(final, sentences[i], total_len - strlen(final));
        }
        
        // Write to file atomically
        if (atomic_write_file(filepath, final) == 0) {
            send_all(ctrl_sock, "WRITE_COMPLETE\n", 15);
            log_message("WRITE completed successfully for %s", filename);
        } else {
            send_all(ctrl_sock, "ERROR Write failed\n", 19);
            log_message("ERROR: Failed to write file %s", filename);
        }
        
        free(final);
    }

    // Cleanup
    free_sentences(sentences, sentence_count);
    free(content);

    // Release sentence lock
    pthread_mutex_lock(&ss.global_lock);
    pthread_mutex_lock(&ss.files[fi].lock);
    ss.files[fi].sentence_locks[sentence_num] = 0;
    pthread_mutex_unlock(&ss.files[fi].lock);
    pthread_mutex_unlock(&ss.global_lock);
    
    log_message("Released lock for %s sentence %d", filename, sentence_num);
}
// ----------------------------------------------------------------------
// END OF CORRECTED WRITE HANDLER
// ----------------------------------------------------------------------

/*handle control commands sent from NM or client (control socket) */
void *control_loop(void *arg) {
    int ctrl_sock = *(int *)arg;
    free(arg);
    char buf[BUFFER_SIZE];

    while (1) {
        memset(buf, 0, sizeof(buf));
        int n = recv(ctrl_sock, buf, sizeof(buf)-1, 0);
        if (n <= 0) { close(ctrl_sock); break; }
        buf[n] = '\0';
        trim_nl(buf);

        if (strncmp(buf, "CREATE", 6) == 0) handle_create_cmd(ctrl_sock, buf);
        else if (strncmp(buf, "READ", 4) == 0) handle_read_cmd(ctrl_sock, buf);
        else if (strncmp(buf, "STREAM", 6) == 0) handle_stream_cmd(ctrl_sock, buf);
        else if (strncmp(buf, "UNDO", 4) == 0) handle_undo_cmd(ctrl_sock, buf);
        else if (strncmp(buf, "WRITE", 5) == 0) handle_write_cmd(ctrl_sock, buf);
        else if (strncmp(buf, "DELETE", 6) == 0) {
            char filename[MAX_PATH_LEN];
            if (sscanf(buf, "DELETE %255s", filename) == 1) {
                char filepath[MAX_PATH_LEN]; get_file_path(filename, filepath, sizeof(filepath));
                if (remove(filepath) == 0) send_all(ctrl_sock, "SUCCESS\n", 8);
                else send_all(ctrl_sock, "ERROR Could not delete\n", 23);
                // remove from local index
                pthread_mutex_lock(&ss.global_lock);
                int fi = find_file_info(filename);
                if (fi >= 0) {
                    pthread_mutex_destroy(&ss.files[fi].lock);
                    if (ss.files[fi].backup) free(ss.files[fi].backup);
                    for (int i = fi; i < ss.file_count - 1; i++) ss.files[i] = ss.files[i+1];
                    ss.file_count--;
                }
                pthread_mutex_unlock(&ss.global_lock);
            } else send_all(ctrl_sock, "ERROR Invalid DELETE\n", 21);
        } else {
            send_all(ctrl_sock, "ERROR Unknown control command\n", 30);
        }
    }
    return NULL;
}

/* register with name server */
void register_with_nm(const char *nm_ip, int nm_port, int client_port) {
    ss.nm_socket = socket(AF_INET, SOCK_STREAM, 0);
    if (ss.nm_socket < 0) { perror("socket"); exit(1); }
    struct sockaddr_in nm_addr; memset(&nm_addr, 0, sizeof(nm_addr));
    nm_addr.sin_family = AF_INET; nm_addr.sin_port = htons(nm_port);
    inet_pton(AF_INET, nm_ip, &nm_addr.sin_addr);

    if (connect(ss.nm_socket, (struct sockaddr *)&nm_addr, sizeof(nm_addr)) < 0) {
        perror("connect nm");
        close(ss.nm_socket); ss.nm_socket = -1; return;
    }

    // count files in STORAGE_DIR
    DIR *d = opendir(STORAGE_DIR);
    int file_count = 0;
    if (d) {
        struct dirent *entry;
        while ((entry = readdir(d)) != NULL) {
            if (entry->d_type == DT_REG) file_count++;
        }
        closedir(d);
    }

    char reg[BUFFER_SIZE];
    snprintf(reg, sizeof(reg), "REGISTER_SS 127.0.0.1 %d %d %d\n", ss.nm_port, client_port, file_count);
    send_all(ss.nm_socket, reg, strlen(reg));

    char resp[128];
    int n = recv(ss.nm_socket, resp, sizeof(resp)-1, 0);
    if (n > 0) { resp[n] = '\0'; log_message("NM response: %s", resp); }

    // send filenames
    d = opendir(STORAGE_DIR);
    if (d) {
        struct dirent *entry;
        while ((entry = readdir(d)) != NULL) {
            if (entry->d_type == DT_REG) {
                char fn[MAX_PATH_LEN];
                snprintf(fn, sizeof(fn), "%s\n", entry->d_name);
                send_all(ss.nm_socket, fn, strlen(fn));
                // wait for ack
                int m = recv(ss.nm_socket, resp, sizeof(resp)-1, 0);
                if (m > 0) { resp[m] = '\0'; /* ignore for now */ }
                // register locally
                pthread_mutex_lock(&ss.global_lock);
                if (ss.file_count < MAX_FILES) {
                    int idx = ss.file_count++;
                    strncpy(ss.files[idx].filename, entry->d_name, MAX_PATH_LEN-1);
                    ss.files[idx].backup = NULL;
                    ss.files[idx].has_backup = 0;
                    pthread_mutex_init(&ss.files[idx].lock, NULL);
                    memset(ss.files[idx].sentence_locks, 0, sizeof(ss.files[idx].sentence_locks));
                }
                pthread_mutex_unlock(&ss.global_lock);
            }
        }
        closedir(d);
    }
    log_message("Registered with NM, %d local files", ss.file_count);
}

/* accept loop for client connections (direct client <-> SS) */
void *accept_loop(void *arg) {
    int server_fd = *(int *)arg;
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t len = sizeof(client_addr);
        int *cs = malloc(sizeof(int));
        *cs = accept(server_fd, (struct sockaddr *)&client_addr, &len);
        if (*cs < 0) { free(cs); perror("accept"); continue; }
        pthread_t t; pthread_create(&t, NULL, control_loop, cs); pthread_detach(t);
    }
    return NULL;
}

/* main */
int main(int argc, char *argv[]) {
    if (argc != 4) {
        fprintf(stderr, "Usage: %s <nm_ip> <nm_port> <client_port>\n", argv[0]);
        return 1;
    }
    strncpy(ss.nm_ip, argv[1], sizeof(ss.nm_ip)-1);
    ss.nm_port = atoi(argv[2]);
    ss.client_port = atoi(argv[3]);
    ss.file_count = 0;
    pthread_mutex_init(&ss.global_lock, NULL);

    mkdir(STORAGE_DIR, 0755);

    char logname[64];
    snprintf(logname, sizeof(logname), "storage_server_%d.log", ss.client_port);
    log_file = fopen(logname, "a");
    if (!log_file) { perror("log"); return 1; }

    register_with_nm(ss.nm_ip, ss.nm_port, ss.client_port);

    // start server socket for clients
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1; setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr; memset(&addr,0,sizeof(addr));
    addr.sin_family = AF_INET; addr.sin_addr.s_addr = INADDR_ANY; addr.sin_port = htons(ss.client_port);
    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    if (listen(server_fd, 50) < 0) { perror("listen"); return 1; }
    log_message("Storage Server listening on %d", ss.client_port);

    pthread_t accept_thread; pthread_create(&accept_thread, NULL, accept_loop, &server_fd); pthread_detach(accept_thread);

    // also listen on nm_socket for NM commands (nm_socket is connected to NM)
    if (ss.nm_socket >= 0) {
        pthread_t nm_thread; int *p = malloc(sizeof(int)); *p = ss.nm_socket; pthread_create(&nm_thread, NULL, control_loop, p); pthread_detach(nm_thread);
    }

    // main thread simply sleeps
    while (1) sleep(3600);

    fclose(log_file);
    return 0;
}