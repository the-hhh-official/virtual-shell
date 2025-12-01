// myshell.c - restructured virtual shell
// Updated: pipelining via /bin/sh -c, external cmds on VFS, path-aware cd,
// interactive line editing with arrow keys and history,
// multi-block file allocation using a FAT chain,
// and persistent history stored inside disk1024.img (.myshell_history).

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <signal.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <termios.h>
#include <ctype.h>

#define SHELL_MAX_INPUT 1024
#define MAX_ARGS 128
#define DISK_SIZE (1024 * 1024 * 1024) // 64MB
#define BLOCK_SIZE 4096

#define COLOR_RESET "\033[0m"
#define COLOR_RED "\033[1;31m"
#define COLOR_GREEN "\033[1;32m"
#define COLOR_BLUE "\033[1;34m"
#define COLOR_YELLOW "\033[1;33m"
#define COLOR_CYAN "\033[1;36m"

#define HISTORY_FILENAME ".myshell_history" // stored in root of VFS

// ================= FILESYSTEM STRUCTURES =================
typedef struct
{
    char magic[16];
    int total_blocks;    // total blocks (metadata + data blocks)
    int metadata_blocks; // number of blocks used for metadata
    int data_blocks;     // number of usable data blocks
    int used_blocks;
    int total_files;
} Superblock;

#define MAX_FILENAME 64
#define MAX_FILES_PER_DIR 64

typedef struct
{
    char filename[MAX_FILENAME];
    int is_directory;
    int size;
    int first_block; // index into DATA blocks (0..data_blocks-1), -1 if no data
    int in_use;
    time_t created_time;
    time_t modified_time;
} FileEntry;

typedef struct
{
    FileEntry files[MAX_FILES_PER_DIR];
    int file_count;
} DirectoryBlock;

// ================= GLOBALS =================
static unsigned char *disk_memory = NULL;
static int disk_fd = -1;
static Superblock *superblock = NULL;
static int *fat_table = NULL;           // length = data_blocks
static DirectoryBlock *root_dir = NULL; // points into disk (block 0)
static DirectoryBlock *current_dir = NULL;
static int current_dir_block = 0; // data-block index of current dir

char *history[200];
int history_count = 0;

char path_stack[256][MAX_FILENAME];
int path_depth = 0;

// derived counts
static int TOTAL_BLOCKS = 0; // DISK_SIZE / BLOCK_SIZE
static int METADATA_BYTES = 0;
static int METADATA_BLOCKS = 0;
static int DATA_BLOCKS = 0; // usable data blocks count

// ============== DECLARATIONS ===============
void print_logo(void);
void init_shell(void);
void load_disk(void);
void save_disk(void);
char *get_prompt(void);
char *read_input(const char *prompt);
char **parse_input(char *input, int *arg_count);
void free_args(char **args);
void execute_command(char **args);

int allocate_block(void);
void free_block(int block_num);
void free_chain(int start_block);
void *get_block(int data_block_index);

FileEntry *find_file(DirectoryBlock *dir, const char *filename);
int create_file(DirectoryBlock *dir, const char *filename, int is_dir);
int delete_file(DirectoryBlock *dir, const char *filename);

// multi-block file helpers
int write_file_from_buffer(FileEntry *fe, unsigned char *buf, int size);
unsigned char *read_file_into_buffer(FileEntry *fe);

// history persistence helpers
void load_history_from_vfs(void);
void append_history_line(const char *line);

// cd helper
int change_dir_path(const char *path);

// export/import helpers
int export_vfs_to_real(const char *real_root);
int import_real_to_vfs(const char *real_root);

// external execution
int is_external_candidate(const char *cmd);
void run_external_with_vfs(char **args, int background);
void run_external_shell_with_vfs(char **args, int background); // for pipes etc.

// builtins
void cmd_mount();
void cmd_unmount();
void cmd_ls();
void cmd_pwd();
void cmd_cd(char **args);
void cmd_mkdir(char **args);
void cmd_rmdir(char **args);
void cmd_touch(char **args);
void cmd_rm(char **args);
void cmd_cp(char **args);
void cmd_mv(char **args);
void cmd_write(char **args);
void cmd_cat(char **args);
void cmd_stat(char **args);
void cmd_history_cmd();
void cmd_help();
void cmd_exit();
void cmd_vexport(char **args);
void cmd_vimport(char **args);

// =================== MAIN ====================
int main()
{
    print_logo();
    init_shell();
    cmd_mount();

    // Load persistent history from .myshell_history in root_dir
    load_history_from_vfs();

    printf("%sWelcome to MyShell (Virtual FS)! Type 'help' for commands.%s\n\n", COLOR_CYAN, COLOR_RESET);

    while (1)
    {
        char *prompt = get_prompt();
        char *input = read_input(prompt);
        if (!input)
        {
            free(prompt);
            continue;
        }

        if (strlen(input) > 0)
        {
            // Append to persistent history file in VFS
            append_history_line(input);
            // Keep up to 200 in-memory for arrow navigation
            if (history_count < 200)
                history[history_count++] = strdup(input);
        }

        int arg_count = 0;
        char **args = parse_input(input, &arg_count);
        if (args && args[0])
            execute_command(args);
        free_args(args);
        free(input);
        free(prompt);
    }
    return 0;
}

// ================= SHELL IMPLEMENTATION ================
void print_logo()
{
    printf("%s\n", COLOR_CYAN);
    printf("   __  __        _____ _          _ _ \n");
    printf("  |  \\/  |      / ____| |        | | |\n");
    printf("  | \\  / |_   _| (___ | |__   ___| | |\n");
    printf("  | |\\/| | | | |\\___ \\| '_ \\ / _ \\ | |\n");
    printf("  | |  | | |_| |____) | | | |  __/ | |\n");
    printf("  |_|  |_|\\__, |_____/|_| |_|\\___|_|_|\n");
    printf("           __/ |                       \n");
    printf("          |___/                        \n");
    printf("%s\n", COLOR_RESET);
}

void init_shell()
{
    // compute derived sizes
    TOTAL_BLOCKS = DISK_SIZE / BLOCK_SIZE; // e.g. 16384 for 64MB
    METADATA_BYTES = (int)(sizeof(Superblock) + TOTAL_BLOCKS * (int)sizeof(int));
    METADATA_BLOCKS = (METADATA_BYTES + BLOCK_SIZE - 1) / BLOCK_SIZE; // may be >1
    DATA_BLOCKS = TOTAL_BLOCKS - METADATA_BLOCKS;

    // ensure disk exists
    if (access("disk1024.img", F_OK) == -1)
    {
        printf("%sCreating new virtual disk...%s\n", COLOR_YELLOW, COLOR_RESET);
        int fd = open("disk1024.img", O_RDWR | O_CREAT, 0644);
        if (fd < 0)
        {
            perror("disk1024.img");
            exit(1);
        }
        if (ftruncate(fd, DISK_SIZE) < 0)
        {
            perror("ftruncate");
            close(fd);
            exit(1);
        }
        close(fd);
    }
    load_disk();
}

void load_disk()
{
    disk_fd = open("disk1024.img", O_RDWR);
    if (disk_fd < 0)
    {
        perror("disk1024.img");
        exit(1);
    }
    disk_memory = malloc(DISK_SIZE);
    if (!disk_memory)
    {
        perror("malloc");
        exit(1);
    }
    ssize_t r = read(disk_fd, disk_memory, DISK_SIZE);
    if (r < 0)
    {
        perror("read");
        free(disk_memory);
        exit(1);
    }

    // wire pointers
    superblock = (Superblock *)disk_memory;
    fat_table = (int *)(disk_memory + sizeof(Superblock));
    // data area begins after metadata blocks
    size_t metadata_bytes = sizeof(Superblock) + TOTAL_BLOCKS * sizeof(int);
    size_t metadata_blocks_local = (metadata_bytes + BLOCK_SIZE - 1) / BLOCK_SIZE;
    unsigned char *data_area = disk_memory + metadata_blocks_local * BLOCK_SIZE;

    // root_dir located in first data block (index 0)
    root_dir = (DirectoryBlock *)data_area; // block 0

    // check magic
    if (strncmp(superblock->magic, "MYFS_V2", 7) != 0)
    {
        // initialize fresh
        memset(disk_memory, 0, DISK_SIZE);
        superblock = (Superblock *)disk_memory;
        fat_table = (int *)(disk_memory + sizeof(Superblock));
        metadata_bytes = sizeof(Superblock) + TOTAL_BLOCKS * sizeof(int);
        metadata_blocks_local = (metadata_bytes + BLOCK_SIZE - 1) / BLOCK_SIZE;
        data_area = disk_memory + metadata_blocks_local * BLOCK_SIZE;
        root_dir = (DirectoryBlock *)data_area;

        strncpy(superblock->magic, "MYFS_V2", 7);
        superblock->total_blocks = TOTAL_BLOCKS;
        superblock->metadata_blocks = METADATA_BLOCKS;
        superblock->data_blocks = DATA_BLOCKS;
        superblock->used_blocks = 1; // root dir block reserved
        superblock->total_files = 0;
        // initialize fat table: 0 = free, -1 = end-of-chain
        for (int i = 0; i < DATA_BLOCKS; ++i)
            fat_table[i] = 0;
        // mark root dir block allocated
        fat_table[0] = -1;
        root_dir->file_count = 0;
        current_dir = root_dir;
        current_dir_block = 0;
        path_depth = 0;
        strcpy(path_stack[0], "/");
        save_disk();
    }
    else
    {
        // load existing
        current_dir = root_dir;
        current_dir_block = 0;
        path_depth = 0;
        strcpy(path_stack[0], "/");
    }
}

void save_disk()
{
    if (disk_fd < 0 || !disk_memory)
        return;
    lseek(disk_fd, 0, SEEK_SET);
    ssize_t w = write(disk_fd, disk_memory, DISK_SIZE);
    if (w != DISK_SIZE)
        perror("save_disk write");
    fsync(disk_fd);
}

char *get_prompt()
{
    char fullpath[1024] = "";
    for (int i = 0; i <= path_depth; ++i)
    {
        if (i == 0)
        {
            strcat(fullpath, "/");
        }
        else
        {
            strcat(fullpath, path_stack[i]);
            if (i < path_depth)
                strcat(fullpath, "/");
        }
    }
    char *prompt = malloc(2048);
    snprintf(prompt, 2048, "%svirtual-shell%s:%s%s%s > ",
             COLOR_GREEN, COLOR_RESET, COLOR_BLUE, fullpath, COLOR_RESET);
    return prompt;
}

// ============ LINE EDITING WITH ARROW KEYS ============
char *read_input(const char *prompt)
{
    struct termios orig_termios, raw;
    if (tcgetattr(STDIN_FILENO, &orig_termios) == -1)
    {
        // fallback to fgets if termios fails
        char *buf = malloc(SHELL_MAX_INPUT);
        if (!buf)
            return NULL;
        printf("%s", prompt);
        fflush(stdout);
        if (!fgets(buf, SHELL_MAX_INPUT, stdin))
        {
            free(buf);
            return NULL;
        }
        buf[strcspn(buf, "\n")] = 0;
        return buf;
    }

    raw = orig_termios;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == -1)
    {
        // fallback
        char *buf = malloc(SHELL_MAX_INPUT);
        if (!buf)
            return NULL;
        printf("%s", prompt);
        fflush(stdout);
        if (!fgets(buf, SHELL_MAX_INPUT, stdin))
        {
            free(buf);
            return NULL;
        }
        buf[strcspn(buf, "\n")] = 0;
        return buf;
    }

    char buf[SHELL_MAX_INPUT];
    int len = 0;
    int cursor = 0;
    int hist_pos = history_count; // one past last

    memset(buf, 0, sizeof(buf));

    // initial print
    write(STDOUT_FILENO, prompt, strlen(prompt));
    fflush(stdout);

    while (1)
    {
        unsigned char c;
        ssize_t r = read(STDIN_FILENO, &c, 1);
        if (r <= 0)
        {
            tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
            return NULL;
        }

        if (c == '\n' || c == '\r')
        {
            write(STDOUT_FILENO, "\n", 1);
            break;
        }
        else if (c == 4) // Ctrl-D
        {
            if (len == 0)
            {
                tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);
                return NULL;
            }
        }
        else if (c == 127 || c == 8) // backspace
        {
            if (cursor > 0)
            {
                memmove(&buf[cursor - 1], &buf[cursor], len - cursor);
                cursor--;
                len--;
            }
        }
        else if (c == 27) // escape sequence (arrows)
        {
            unsigned char seq[2];
            if (read(STDIN_FILENO, &seq[0], 1) != 1)
                continue;
            if (read(STDIN_FILENO, &seq[1], 1) != 1)
                continue;
            if (seq[0] == '[')
            {
                if (seq[1] == 'A') // up
                {
                    if (history_count > 0 && hist_pos > 0)
                    {
                        hist_pos--;
                        strncpy(buf, history[hist_pos], SHELL_MAX_INPUT - 1);
                        buf[SHELL_MAX_INPUT - 1] = '\0';
                        len = (int)strlen(buf);
                        cursor = len;
                    }
                }
                else if (seq[1] == 'B') // down
                {
                    if (hist_pos < history_count - 1)
                    {
                        hist_pos++;
                        strncpy(buf, history[hist_pos], SHELL_MAX_INPUT - 1);
                        buf[SHELL_MAX_INPUT - 1] = '\0';
                        len = (int)strlen(buf);
                        cursor = len;
                    }
                    else if (hist_pos == history_count - 1)
                    {
                        hist_pos = history_count;
                        len = 0;
                        cursor = 0;
                        buf[0] = '\0';
                    }
                }
                else if (seq[1] == 'C') // right
                {
                    if (cursor < len)
                        cursor++;
                }
                else if (seq[1] == 'D') // left
                {
                    if (cursor > 0)
                        cursor--;
                }
            }
        }
        else if (isprint(c))
        {
            if (len < SHELL_MAX_INPUT - 1)
            {
                memmove(&buf[cursor + 1], &buf[cursor], len - cursor);
                buf[cursor] = c;
                cursor++;
                len++;
            }
        }

        // redraw line
        printf("\r");
        printf("%s", prompt);
        fwrite(buf, 1, len, stdout);
        printf("\033[K"); // clear to end of line

        int move_left = len - cursor;
        if (move_left > 0)
        {
            printf("\033[%dD", move_left);
        }
        fflush(stdout);
    }

    tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios);

    char *out = malloc(len + 1);
    if (!out)
        return NULL;
    memcpy(out, buf, len);
    out[len] = '\0';
    return out;
}

char **parse_input(char *input, int *arg_count)
{
    char **args = calloc(MAX_ARGS, sizeof(char *));
    char *p = input;
    int count = 0;
    while (*p)
    {
        while (*p && (*p == ' ' || *p == '\t'))
            p++;
        if (!*p)
            break;
        char *start;
        if (*p == '"')
        {
            p++;
            start = p;
            while (*p && *p != '"')
                p++;
            int len = p - start;
            args[count] = malloc(len + 1);
            strncpy(args[count], start, len);
            args[count][len] = '\0';
            if (*p == '"')
                p++;
        }
        else
        {
            start = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            int len = p - start;
            args[count] = malloc(len + 1);
            strncpy(args[count], start, len);
            args[count][len] = '\0';
        }
        count++;
        if (count >= MAX_ARGS - 1)
            break;
    }
    args[count] = NULL;
    *arg_count = count;
    return args;
}

void free_args(char **args)
{
    if (!args)
        return;
    for (int i = 0; args[i]; ++i)
        free(args[i]);
    free(args);
}

// ================= FAT + BLOCK =================
int allocate_block()
{
    for (int i = 0; i < DATA_BLOCKS; ++i)
    {
        if (fat_table[i] == 0)
        {
            fat_table[i] = -1; // default end-of-chain for a new block
            superblock->used_blocks++;
            return i;
        }
    }
    return -1;
}

void free_block(int block_num)
{
    if (block_num >= 0 && block_num < DATA_BLOCKS)
    {
        fat_table[block_num] = 0; // mark free
        if (superblock->used_blocks > 0)
            superblock->used_blocks--;
        // zero block memory
        void *b = get_block(block_num);
        if (b)
            memset(b, 0, BLOCK_SIZE);
    }
}

// free entire FAT chain starting at start_block
void free_chain(int start_block)
{
    int cur = start_block;
    while (cur != -1 && cur >= 0 && cur < DATA_BLOCKS)
    {
        int next = fat_table[cur];
        free_block(cur);
        cur = next;
    }
}

void *get_block(int data_block_index)
{
    if (data_block_index < 0 || data_block_index >= DATA_BLOCKS)
        return NULL;
    // compute data area start
    size_t metadata_bytes = sizeof(Superblock) + TOTAL_BLOCKS * sizeof(int);
    size_t metadata_blocks_local = (metadata_bytes + BLOCK_SIZE - 1) / BLOCK_SIZE;
    unsigned char *data_area = disk_memory + metadata_blocks_local * BLOCK_SIZE;
    return (void *)(data_area + ((size_t)data_block_index * BLOCK_SIZE));
}

// Write a full file from a buffer, allocating as many blocks as needed
int write_file_from_buffer(FileEntry *fe, unsigned char *buf, int size)
{
    if (!fe)
        return -1;

    // free previous data chain
    if (fe->first_block >= 0)
    {
        free_chain(fe->first_block);
        fe->first_block = -1;
    }

    if (size <= 0)
    {
        fe->size = 0;
        fe->modified_time = time(NULL);
        return 0;
    }

    int blocks_needed = (size + BLOCK_SIZE - 1) / BLOCK_SIZE;
    int *blocks = (int *)malloc(sizeof(int) * blocks_needed);
    if (!blocks)
    {
        printf("write_file_from_buffer: memory allocation failed\n");
        return -1;
    }

    for (int i = 0; i < blocks_needed; ++i)
    {
        blocks[i] = allocate_block();
        if (blocks[i] < 0)
        {
            printf("write_file_from_buffer: no space left on device\n");
            // rollback
            for (int j = 0; j < i; ++j)
                free_block(blocks[j]);
            free(blocks);
            return -1;
        }
    }

    // link chain
    for (int i = 0; i < blocks_needed - 1; ++i)
        fat_table[blocks[i]] = blocks[i + 1];
    fat_table[blocks[blocks_needed - 1]] = -1;

    // write data into blocks
    int remaining = size;
    int offset = 0;
    for (int i = 0; i < blocks_needed; ++i)
    {
        void *blk = get_block(blocks[i]);
        int chunk = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
        memset(blk, 0, BLOCK_SIZE);
        memcpy(blk, buf + offset, chunk);
        remaining -= chunk;
        offset += chunk;
    }

    fe->first_block = blocks[0];
    fe->size = size;
    fe->modified_time = time(NULL);
    free(blocks);
    return 0;
}

// Read full file into a heap buffer (caller must free)
unsigned char *read_file_into_buffer(FileEntry *fe)
{
    if (!fe || fe->size <= 0 || fe->first_block < 0)
        return NULL;

    unsigned char *buf = (unsigned char *)malloc(fe->size);
    if (!buf)
        return NULL;

    int remaining = fe->size;
    int offset = 0;
    int block = fe->first_block;
    while (block != -1 && remaining > 0)
    {
        void *blk = get_block(block);
        if (!blk)
        {
            free(buf);
            return NULL;
        }
        int chunk = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
        memcpy(buf + offset, blk, chunk);
        offset += chunk;
        remaining -= chunk;
        block = fat_table[block];
    }
    return buf;
}

// ================= FILESYSTEM HELPERS =================
FileEntry *find_file(DirectoryBlock *dir, const char *filename)
{
    if (!dir || !filename)
        return NULL;
    for (int i = 0; i < dir->file_count; ++i)
    {
        if (dir->files[i].in_use && strcmp(dir->files[i].filename, filename) == 0)
            return &dir->files[i];
    }
    return NULL;
}

/*
 * create_file:
 *  - Returns 0 on success, -1 on failure.
 *  - For regular files: no data block allocated yet (first_block = -1).
 *  - For directories: allocates one block, first_block = that block, and zeroes a DirectoryBlock.
 */
int create_file(DirectoryBlock *dir, const char *filename, int is_dir)
{
    if (!dir || !filename)
        return -1;
    if (dir->file_count >= MAX_FILES_PER_DIR)
        return -1;
    if (find_file(dir, filename))
        return -1; // already exists

    FileEntry *fe = &dir->files[dir->file_count++];
    memset(fe, 0, sizeof(FileEntry));
    strncpy(fe->filename, filename, MAX_FILENAME - 1);
    fe->filename[MAX_FILENAME - 1] = '\0';
    fe->is_directory = is_dir;
    fe->size = 0;
    fe->first_block = -1;
    fe->in_use = 1;
    fe->created_time = fe->modified_time = time(NULL);
    superblock->total_files++;

    if (is_dir)
    {
        int b = allocate_block();
        if (b < 0)
        {
            // rollback
            fe->in_use = 0;
            dir->file_count--;
            superblock->total_files--;
            return -1;
        }
        fe->first_block = b;
        DirectoryBlock *nb = (DirectoryBlock *)get_block(b);
        if (nb)
        {
            nb->file_count = 0;
        }
    }
    return 0;
}

int delete_file(DirectoryBlock *dir, const char *filename)
{
    if (!dir || !filename)
        return -1;
    for (int i = 0; i < dir->file_count; ++i)
    {
        FileEntry *fe = &dir->files[i];
        if (fe->in_use && strcmp(fe->filename, filename) == 0)
        {
            // if directory, ensure empty
            if (fe->is_directory)
            {
                DirectoryBlock *db = (DirectoryBlock *)get_block(fe->first_block);
                if (db && db->file_count > 0)
                    return -1; // not empty
            }

            if (fe->first_block >= 0)
                free_chain(fe->first_block);

            fe->in_use = 0;
            if (i != dir->file_count - 1)
                dir->files[i] = dir->files[dir->file_count - 1];
            dir->file_count--;
            superblock->total_files--;
            return 0;
        }
    }
    return -1;
}

// ================= HISTORY PERSISTENCE =================

// Load existing history from .myshell_history in root_dir
void load_history_from_vfs(void)
{
    if (!root_dir)
        return;

    FileEntry *fe = find_file(root_dir, HISTORY_FILENAME);
    if (!fe || fe->is_directory || fe->size <= 0)
        return;

    unsigned char *buf_u = read_file_into_buffer(fe);
    if (!buf_u)
        return;

    char *buf = (char *)buf_u;
    int size = fe->size;
    int start = 0;

    for (int i = 0; i <= size; ++i)
    {
        if (i == size || buf[i] == '\n')
        {
            int len = i - start;
            if (len > 0 && history_count < 200)
            {
                char *line = (char *)malloc(len + 1);
                if (!line)
                    break;
                memcpy(line, buf + start, len);
                line[len] = '\0';
                history[history_count++] = line;
            }
            start = i + 1;
        }
    }

    free(buf_u);
}

// Append one command line to .myshell_history in root_dir
void append_history_line(const char *line)
{
    if (!root_dir || !line || !*line)
        return;

    FileEntry *fe = find_file(root_dir, HISTORY_FILENAME);
    if (!fe)
    {
        // create history file in root
        if (create_file(root_dir, HISTORY_FILENAME, 0) < 0)
            return;
        fe = find_file(root_dir, HISTORY_FILENAME);
        if (!fe)
            return;
    }

    unsigned char *old = NULL;
    int old_size = 0;
    if (fe->size > 0)
    {
        old = read_file_into_buffer(fe);
        if (!old)
            return;
        old_size = fe->size;
    }

    int line_len = (int)strlen(line);
    int new_size = old_size + line_len + 1; // + '\n'
    unsigned char *buf = (unsigned char *)malloc(new_size);
    if (!buf)
    {
        if (old)
            free(old);
        return;
    }

    if (old && old_size > 0)
        memcpy(buf, old, old_size);
    memcpy(buf + old_size, line, line_len);
    buf[old_size + line_len] = '\n';

    write_file_from_buffer(fe, buf, new_size);
    free(buf);
    if (old)
        free(old);
}

// ================= VFS EXPORT / IMPORT =================

// export_vfs_to_real: create a mirror of the entire VFS under real_root
static int export_node_recursive(int data_block_idx, const char *real_path)
{
    // data_block_idx points to a DirectoryBlock
    DirectoryBlock *dir = (DirectoryBlock *)get_block(data_block_idx);
    if (!dir)
        return -1;
    mkdir(real_path, 0755); // ignore error if exists

    for (int i = 0; i < dir->file_count; ++i)
    {
        FileEntry *fe = &dir->files[i];
        if (!fe->in_use)
            continue;
        char newpath[PATH_MAX];
        snprintf(newpath, sizeof(newpath), "%s/%s", real_path, fe->filename);
        if (fe->is_directory)
        {
            export_node_recursive(fe->first_block, newpath);
        }
        else
        {
            FILE *fp = fopen(newpath, "wb");
            if (!fp)
                continue;
            int remaining = fe->size;
            int block = fe->first_block;
            while (block != -1 && remaining > 0)
            {
                void *blk = get_block(block);
                if (!blk)
                    break;
                int chunk = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
                fwrite(blk, 1, chunk, fp);
                remaining -= chunk;
                block = fat_table[block];
            }
            fclose(fp);
        }
    }
    return 0;
}

int export_vfs_to_real(const char *real_root)
{
    if (!real_root)
        return -1;
    // recursively export from root_dir (data block 0)
    return export_node_recursive(0, real_root);
}

// import: read all regular files/dirs from real_root and update VFS accordingly

static DirectoryBlock *get_or_create_dir_by_path(const char *path)
{
    // path like "a/b/c" relative to root
    DirectoryBlock *dir = root_dir;
    if (!path || strlen(path) == 0)
        return dir;
    char tmp[PATH_MAX];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *tok = strtok(tmp, "/");
    while (tok)
    {
        FileEntry *fe = find_file(dir, tok);
        if (!fe)
        {
            // create dir
            if (create_file(dir, tok, 1) < 0)
                return NULL;
            fe = find_file(dir, tok);
        }
        if (!fe || !fe->is_directory)
            return NULL;
        dir = (DirectoryBlock *)get_block(fe->first_block);
        tok = strtok(NULL, "/");
    }
    return dir;
}

static void import_node_recursive(const char *real_path, const char *rel_path)
{
    DIR *d = opendir(real_path);
    if (!d)
        return;
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL)
    {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char child_real[PATH_MAX];
        snprintf(child_real, sizeof(child_real), "%s/%s", real_path, entry->d_name);

        struct stat st;
        if (stat(child_real, &st) != 0)
            continue;

        char child_rel[PATH_MAX];
        if (strlen(rel_path) == 0)
            snprintf(child_rel, sizeof(child_rel), "%s", entry->d_name);
        else
            snprintf(child_rel, sizeof(child_rel), "%s/%s", rel_path, entry->d_name);

        if (S_ISDIR(st.st_mode))
        {
            // ensure directory exists in vfs
            DirectoryBlock *parent = get_or_create_dir_by_path(rel_path);
            if (!parent)
                continue;
            // create dir entry if missing
            FileEntry *fe = find_file(parent, entry->d_name);
            if (!fe)
                create_file(parent, entry->d_name, 1);
            // recurse
            import_node_recursive(child_real, child_rel);
        }
        else if (S_ISREG(st.st_mode))
        {
            FILE *fp = fopen(child_real, "rb");
            if (!fp)
                continue;
            fseek(fp, 0, SEEK_END);
            long size = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (size < 0)
            {
                fclose(fp);
                continue;
            }
            unsigned char *buf = NULL;
            if (size > 0)
            {
                buf = (unsigned char *)malloc(size);
                if (!buf)
                {
                    fclose(fp);
                    continue;
                }
                fread(buf, 1, size, fp);
            }
            fclose(fp);

            DirectoryBlock *parent = get_or_create_dir_by_path(rel_path);
            if (!parent)
            {
                if (buf)
                    free(buf);
                continue;
            }

            // file name is last component of child_rel
            char *name = strrchr(child_rel, '/');
            char fname[MAX_FILENAME];
            if (name)
                strncpy(fname, name + 1, MAX_FILENAME - 1);
            else
                strncpy(fname, child_rel, MAX_FILENAME - 1);
            fname[MAX_FILENAME - 1] = '\0';

            FileEntry *fe = find_file(parent, fname);
            if (!fe)
            {
                if (create_file(parent, fname, 0) < 0)
                {
                    if (buf)
                        free(buf);
                    continue;
                }
                fe = find_file(parent, fname);
            }

            if (buf)
            {
                write_file_from_buffer(fe, buf, (int)size);
                free(buf);
            }
            else
            {
                // empty file
                write_file_from_buffer(fe, NULL, 0);
            }
        }
    }
    closedir(d);
}

int import_real_to_vfs(const char *real_root)
{
    if (!real_root)
        return -1;
    import_node_recursive(real_root, "");
    save_disk();
    return 0;
}

// ================ EXTERNAL PROGRAM SUPPORT ==================
int is_external_candidate(const char *cmd)
{
    if (!cmd)
        return 0;
    // everything not recognized as builtin will be treated as external
    return 1;
}

/*
 * Run a "simple" external command (no pipes) on an exported VFS,
 * from the current virtual directory.
 */
void run_external_with_vfs(char **args, int background)
{
    if (!args || !args[0])
        return;

    if (background)
    {
        printf("Background execution for external VFS commands not supported; running in foreground.\n");
        background = 0;
    }

    char temp_dir_template[] = "/tmp/vfsXXXXXX";
    char *tmpd = mkdtemp(temp_dir_template);
    if (!tmpd)
    {
        perror("mkdtemp");
        return;
    }

    // export entire vfs into tmpd
    if (export_vfs_to_real(tmpd) != 0)
    {
        fprintf(stderr, "myshell: export failed\n");
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
        return;
    }

    pid_t pid = fork();
    if (pid < 0)
    {
        perror("fork");
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
        return;
    }

    if (pid == 0)
    {
        // child
        if (chdir(tmpd) != 0)
        {
            perror("chdir");
            exit(1);
        }
        // change into current virtual directory inside the exported tree
        for (int i = 1; i <= path_depth; ++i)
        {
            if (strcmp(path_stack[i], "/") == 0)
                continue;
            if (chdir(path_stack[i]) != 0)
            {
                perror("chdir (vfs cwd)");
                exit(1);
            }
        }

        execvp(args[0], args);
        // exec failed
        perror("execvp");
        exit(127);
    }
    else
    {
        int status;
        waitpid(pid, &status, 0);
        // import changes back
        import_real_to_vfs(tmpd);
        // cleanup
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
    }
}

/*
 * Run a full shell pipeline or complex command (with '|', etc.)
 * via /bin/sh -c on an exported VFS, from current virtual dir.
 */
void run_external_shell_with_vfs(char **args, int background)
{
    if (!args || !args[0])
        return;

    if (background)
    {
        printf("Background execution for external VFS commands not supported; running in foreground.\n");
        background = 0;
    }

    char cmdline[4096];
    cmdline[0] = '\0';

    for (int i = 0; args[i]; ++i)
    {
        if (i > 0)
            strncat(cmdline, " ", sizeof(cmdline) - strlen(cmdline) - 1);
        strncat(cmdline, args[i], sizeof(cmdline) - strlen(cmdline) - 1);
    }

    char temp_dir_template[] = "/tmp/vfsXXXXXX";
    char *tmpd = mkdtemp(temp_dir_template);
    if (!tmpd)
    {
        perror("mkdtemp");
        return;
    }

    if (export_vfs_to_real(tmpd) != 0)
    {
        fprintf(stderr, "myshell: export failed\n");
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
        return;
    }

    pid_t pid = fork();
    if (pid < 0)
    {
        perror("fork");
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
        return;
    }

    if (pid == 0)
    {
        if (chdir(tmpd) != 0)
        {
            perror("chdir");
            exit(1);
        }
        // change into current virtual directory path
        for (int i = 1; i <= path_depth; ++i)
        {
            if (strcmp(path_stack[i], "/") == 0)
                continue;
            if (chdir(path_stack[i]) != 0)
            {
                perror("chdir (vfs cwd)");
                exit(1);
            }
        }

        execl("/bin/sh", "sh", "-c", cmdline, (char *)NULL);
        perror("execl");
        exit(127);
    }
    else
    {
        int status;
        waitpid(pid, &status, 0);
        import_real_to_vfs(tmpd);
        char rmcmd[PATH_MAX];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpd);
        system(rmcmd);
    }
}

// ================= COMMAND DISPATCHER =================
void execute_command(char **args)
{
    if (!args || !args[0])
        return;
    int argc = 0;
    while (args[argc])
        ++argc;

    int background = 0;
    if (argc > 0 && strcmp(args[argc - 1], "&") == 0)
    {
        background = 1;
        free(args[argc - 1]);
        args[argc - 1] = NULL;
        argc--;
    }

    // detect presence of a pipe
    int has_pipe = 0;
    for (int i = 0; i < argc; ++i)
    {
        if (strcmp(args[i], "|") == 0)
        {
            has_pipe = 1;
            break;
        }
    }

    if (has_pipe)
    {
        // treat the whole command line as an external shell pipeline operating on VFS
        run_external_shell_with_vfs(args, background);
        return;
    }

    // Builtins (no piping)
    if (strcmp(args[0], "help") == 0)
    {
        cmd_help();
        return;
    }
    if (strcmp(args[0], "ls") == 0)
    {
        cmd_ls();
        return;
    }
    if (strcmp(args[0], "pwd") == 0)
    {
        cmd_pwd();
        return;
    }
    if (strcmp(args[0], "cd") == 0)
    {
        cmd_cd(args);
        return;
    }
    if (strcmp(args[0], "mkdir") == 0)
    {
        cmd_mkdir(args);
        return;
    }
    if (strcmp(args[0], "rmdir") == 0)
    {
        cmd_rmdir(args);
        return;
    }
    if (strcmp(args[0], "touch") == 0)
    {
        cmd_touch(args);
        return;
    }
    if (strcmp(args[0], "rm") == 0)
    {
        cmd_rm(args);
        return;
    }
    if (strcmp(args[0], "cp") == 0)
    {
        cmd_cp(args);
        return;
    }
    if (strcmp(args[0], "mv") == 0)
    {
        cmd_mv(args);
        return;
    }
    if (strcmp(args[0], "write") == 0)
    {
        cmd_write(args);
        return;
    }
    if (strcmp(args[0], "cat") == 0)
    {
        cmd_cat(args);
        return;
    }
    if (strcmp(args[0], "stat") == 0)
    {
        cmd_stat(args);
        return;
    }
    if (strcmp(args[0], "history") == 0)
    {
        cmd_history_cmd();
        return;
    }
    if (strcmp(args[0], "mount") == 0)
    {
        cmd_mount();
        return;
    }
    if (strcmp(args[0], "unmount") == 0)
    {
        cmd_unmount();
        return;
    }
    if (strcmp(args[0], "exit") == 0)
    {
        cmd_exit();
        return;
    }
    if (strcmp(args[0], "vexport") == 0)
    {
        cmd_vexport(args);
        return;
    }
    if (strcmp(args[0], "vimport") == 0)
    {
        cmd_vimport(args);
        return;
    }

    // external (simple, no pipes)
    if (is_external_candidate(args[0]))
    {
        run_external_with_vfs(args, background);
        return;
    }

    fprintf(stderr, "Unknown command: %s\n", args[0]);
}

// ================= BUILTIN IMPLEMENTATIONS =================
void cmd_help()
{
    printf("Builtins:\n");
    printf("  ls cd pwd mkdir rmdir touch rm cp mv write cat stat history help exit\n");
    printf("  vexport <vfile> <hostpath>   - export virtual file to host path\n");
    printf("  vimport <hostpath> <vfile>   - import host file into virtual filesystem\n");
    printf("External programs (nano,gcc,make,grep,ps,top,kill,...) will be run on host,\n");
    printf("but the shell auto-exports/imports virtual files and runs them from your\n");
    printf("current virtual directory. Piping like 'grep x a.txt | sort' is supported.\n");
}

void cmd_mount()
{
    printf("%sMounted virtual disk.%s\n", COLOR_GREEN, COLOR_RESET);
}

void cmd_unmount()
{
    save_disk();
    printf("%sDisk unmounted and saved.%s\n", COLOR_YELLOW, COLOR_RESET);
}

void cmd_ls()
{
    if (!current_dir)
        return;
    if (current_dir->file_count == 0)
    {
        printf("Directory empty.\n");
        return;
    }
    for (int i = 0; i < current_dir->file_count; ++i)
    {
        FileEntry *fe = &current_dir->files[i];
        if (!fe->in_use)
            continue;
        printf("%s%s%s\t%s", fe->is_directory ? COLOR_BLUE : COLOR_GREEN,
               fe->filename, COLOR_RESET, ctime(&fe->modified_time));
    }
}

void cmd_pwd()
{
    char fullpath[1024] = "";
    for (int i = 0; i <= path_depth; ++i)
    {
        if (i == 0)
            strcat(fullpath, "/");
        else
        {
            strcat(fullpath, path_stack[i]);
            if (i < path_depth)
                strcat(fullpath, "/");
        }
    }
    printf("%s\n", fullpath);
}

// ---- cd with path support: cd a/b/c, cd /x/y, cd .., cd . ----
int change_dir_path(const char *path)
{
    if (!path || strlen(path) == 0 || strcmp(path, "/") == 0)
    {
        current_dir = root_dir;
        current_dir_block = 0;
        path_depth = 0;
        strcpy(path_stack[0], "/");
        return 0;
    }

    // Build absolute path components from root
    char comps[256][MAX_FILENAME];
    int comp_count = 0;

    // start from current dir, unless absolute path
    if (path[0] != '/')
    {
        for (int i = 1; i <= path_depth; ++i)
        {
            strncpy(comps[comp_count], path_stack[i], MAX_FILENAME - 1);
            comps[comp_count][MAX_FILENAME - 1] = '\0';
            comp_count++;
        }
    }

    char tmp[PATH_MAX];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    char *token = strtok(tmp, "/");
    while (token)
    {
        if (strcmp(token, ".") == 0 || strcmp(token, "") == 0)
        {
            // ignore
        }
        else if (strcmp(token, "..") == 0)
        {
            if (comp_count > 0)
                comp_count--;
        }
        else
        {
            if (comp_count < 256)
            {
                strncpy(comps[comp_count], token, MAX_FILENAME - 1);
                comps[comp_count][MAX_FILENAME - 1] = '\0';
                comp_count++;
            }
            else
            {
                return -1;
            }
        }
        token = strtok(NULL, "/");
    }

    // walk from root using comps
    DirectoryBlock *dir = root_dir;
    int block = 0;
    for (int i = 0; i < comp_count; ++i)
    {
        FileEntry *fe = find_file(dir, comps[i]);
        if (!fe || !fe->is_directory)
            return -1;
        block = fe->first_block;
        dir = (DirectoryBlock *)get_block(block);
        if (!dir)
            return -1;
    }

    // commit changes
    current_dir = dir;
    current_dir_block = (comp_count == 0) ? 0 : block;
    path_depth = comp_count;
    strcpy(path_stack[0], "/");
    for (int i = 0; i < comp_count; ++i)
    {
        strncpy(path_stack[i + 1], comps[i], MAX_FILENAME - 1);
        path_stack[i + 1][MAX_FILENAME - 1] = '\0';
    }
    return 0;
}

void cmd_cd(char **args)
{
    if (!args[1])
    {
        if (change_dir_path("/") != 0)
            printf("cd: failed\n");
        return;
    }
    if (change_dir_path(args[1]) != 0)
        printf("cd: Directory not found\n");
}

void cmd_mkdir(char **args)
{
    if (!args[1])
    {
        printf("mkdir: specify name\n");
        return;
    }
    if (find_file(current_dir, args[1]))
    {
        printf("mkdir: exists\n");
        return;
    }
    if (create_file(current_dir, args[1], 1) == -1)
        printf("mkdir: failed (dir full or no space)\n");
}

void cmd_rmdir(char **args)
{
    if (!args[1])
    {
        printf("rmdir: specify name\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe || !fe->is_directory)
    {
        printf("rmdir: not found\n");
        return;
    }
    DirectoryBlock *dir = (DirectoryBlock *)get_block(fe->first_block);
    if (dir->file_count > 0)
    {
        printf("rmdir: directory not empty\n");
        return;
    }
    if (delete_file(current_dir, args[1]) != 0)
        printf("rmdir: failed\n");
}

void cmd_touch(char **args)
{
    if (!args[1])
    {
        printf("touch: specify filename\n");
        return;
    }
    if (find_file(current_dir, args[1]))
    {
        printf("touch: exists\n");
        return;
    }
    if (create_file(current_dir, args[1], 0) == -1)
        printf("touch: failed\n");
}

void cmd_rm(char **args)
{
    if (!args[1])
    {
        printf("rm: specify filename\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe || fe->is_directory)
    {
        printf("rm: file not found\n");
        return;
    }
    if (delete_file(current_dir, args[1]) != 0)
        printf("rm: failed\n");
}

void cmd_cp(char **args)
{
    if (!args[1] || !args[2])
    {
        printf("cp: src dst required\n");
        return;
    }
    FileEntry *src = find_file(current_dir, args[1]);
    if (!src || src->is_directory)
    {
        printf("cp: src not found or is directory\n");
        return;
    }
    if (find_file(current_dir, args[2]))
    {
        printf("cp: dest exists\n");
        return;
    }
    if (create_file(current_dir, args[2], 0) == -1)
    {
        printf("cp: failed to create dest\n");
        return;
    }
    FileEntry *dst = find_file(current_dir, args[2]);

    if (src->size <= 0)
    {
        write_file_from_buffer(dst, NULL, 0);
        return;
    }

    unsigned char *buf = read_file_into_buffer(src);
    if (!buf)
    {
        printf("cp: read error\n");
        return;
    }
    if (write_file_from_buffer(dst, buf, src->size) != 0)
        printf("cp: write error\n");
    free(buf);
}

void cmd_mv(char **args)
{
    if (!args[1] || !args[2])
    {
        printf("mv: src dst required\n");
        return;
    }
    FileEntry *src = find_file(current_dir, args[1]);
    if (!src)
    {
        printf("mv: src not found\n");
        return;
    }
    if (find_file(current_dir, args[2]))
    {
        printf("mv: dest exists\n");
        return;
    }
    strncpy(src->filename, args[2], MAX_FILENAME - 1);
    src->filename[MAX_FILENAME - 1] = '\0';
    src->modified_time = time(NULL);
}

void cmd_write(char **args)
{
    if (!args[1])
    {
        printf("write: filename required\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe || fe->is_directory)
    {
        printf("write: file not found\n");
        return;
    }
    printf("Enter text (terminate with a single '.' on its own line):\n");

    char line[1024];
    char *buf = NULL;
    int buf_size = 0;
    int total = 0;
    while (fgets(line, sizeof(line), stdin))
    {
        if (strcmp(line, ".\n") == 0 || strcmp(line, ".\r\n") == 0)
            break;
        int l = (int)strlen(line);
        if (total + l > buf_size)
        {
            int new_size = (buf_size == 0) ? 4096 : buf_size * 2;
            while (new_size < total + l)
                new_size *= 2;
            char *nbuf = realloc(buf, new_size);
            if (!nbuf)
            {
                printf("write: memory error\n");
                free(buf);
                return;
            }
            buf = nbuf;
            buf_size = new_size;
        }
        memcpy(buf + total, line, l);
        total += l;
    }

    if (write_file_from_buffer(fe, (unsigned char *)buf, total) != 0)
        printf("write: failed to write file\n");
    free(buf);
}

void cmd_cat(char **args)
{
    if (!args[1])
    {
        printf("cat: filename required\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe || fe->is_directory)
    {
        printf("cat: file not found\n");
        return;
    }
    if (fe->size <= 0 || fe->first_block < 0)
    {
        printf("\n");
        return;
    }

    int remaining = fe->size;
    int block = fe->first_block;
    while (block != -1 && remaining > 0)
    {
        void *blk = get_block(block);
        if (!blk)
        {
            printf("cat: block error\n");
            return;
        }
        int chunk = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
        fwrite(blk, 1, chunk, stdout);
        remaining -= chunk;
        block = fat_table[block];
    }
    printf("\n");
}

void cmd_stat(char **args)
{
    if (!args[1])
    {
        printf("stat: filename required\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe)
    {
        printf("stat: not found\n");
        return;
    }
    printf("Name: %s\n", fe->filename);
    printf("Directory: %s\n", fe->is_directory ? "Yes" : "No");
    printf("Size: %d bytes\n", fe->size);
    printf("First block: %d\n", fe->first_block);
    printf("Created: %s", ctime(&fe->created_time));
    printf("Modified: %s", ctime(&fe->modified_time));
}

void cmd_history_cmd()
{
    for (int i = 0; i < history_count; ++i)
        printf("%d: %s\n", i + 1, history[i]);
}

void cmd_vexport(char **args)
{
    if (!args[1] || !args[2])
    {
        printf("vexport: vfile hostpath\n");
        return;
    }
    FileEntry *fe = find_file(current_dir, args[1]);
    if (!fe || fe->is_directory)
    {
        printf("vexport: source not found or is dir\n");
        return;
    }
    int fd = open(args[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        perror("vexport open");
        return;
    }

    int remaining = fe->size;
    int block = fe->first_block;
    while (block != -1 && remaining > 0)
    {
        void *blk = get_block(block);
        if (!blk)
        {
            printf("vexport: block error\n");
            close(fd);
            return;
        }
        int chunk = remaining > BLOCK_SIZE ? BLOCK_SIZE : remaining;
        if (write(fd, blk, chunk) != chunk)
        {
            perror("vexport write");
            break;
        }
        remaining -= chunk;
        block = fat_table[block];
    }
    close(fd);
    printf("vexport: exported %s -> %s\n", args[1], args[2]);
}

void cmd_vimport(char **args)
{
    if (!args[1] || !args[2])
    {
        printf("vimport: hostpath vfile\n");
        return;
    }
    int fd = open(args[1], O_RDONLY);
    if (fd < 0)
    {
        perror("vimport open");
        return;
    }

    struct stat st;
    if (fstat(fd, &st) < 0)
    {
        perror("vimport fstat");
        close(fd);
        return;
    }

    off_t size = st.st_size;
    unsigned char *buf = NULL;
    if (size > 0)
    {
        buf = (unsigned char *)malloc(size);
        if (!buf)
        {
            printf("vimport: memory error\n");
            close(fd);
            return;
        }
        ssize_t r = read(fd, buf, size);
        if (r < 0)
        {
            perror("vimport read");
            free(buf);
            close(fd);
            return;
        }
        size = r;
    }
    close(fd);

    FileEntry *fe = find_file(current_dir, args[2]);
    if (!fe)
    {
        if (create_file(current_dir, args[2], 0) < 0)
        {
            printf("vimport: failed to create vfile\n");
            if (buf)
                free(buf);
            return;
        }
        fe = find_file(current_dir, args[2]);
    }

    if (buf)
    {
        if (write_file_from_buffer(fe, buf, (int)size) != 0)
            printf("vimport: failed to write into vfile\n");
        free(buf);
    }
    else
    {
        write_file_from_buffer(fe, NULL, 0);
    }
    printf("vimport: imported %s -> %s\n", args[1], args[2]);
}

void cmd_exit()
{
    save_disk();
    printf("Exiting and saved disk1024.img\n");
    exit(0);
}

// EOF
