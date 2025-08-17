#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <pty.h>
#include <signal.h>
#include <errno.h>

#define MAX_SESSIONS 16
#define MAX_SESSION_NAME 64
#define MAX_CLIENTS_PER_SESSION 8
#define SOCKET_PATH "/tmp/tmux_socket"
#define BUFFER_SIZE 1024

// Message types between client and server
typedef enum {
    MSG_CREATE_SESSION,
    MSG_ATTACH_SESSION,
    MSG_DETACH_SESSION,
    MSG_LIST_SESSIONS,
    MSG_DATA,
    MSG_RESIZE,
    MSG_ERROR,
    MSG_SUCCESS
} msg_type_t;

// Message structure
typedef struct {
    msg_type_t type;
    int session_id;
    char session_name[MAX_SESSION_NAME];
    int rows, cols;
    int data_len;
    char data[BUFFER_SIZE];
} message_t;

// Session structure
typedef struct {
    int id;
    char name[MAX_SESSION_NAME];
    pid_t shell_pid;
    int master_fd;
    int client_fds[MAX_CLIENTS_PER_SESSION];  // Multiple clients can attach
    int client_count;
    int active;
    struct winsize ws;
} session_t;

// Global state
session_t sessions[MAX_SESSIONS];
int session_count = 0;
int server_socket = -1;

// Global variable to track current session for WINCH handling
int current_attached_session = -1;

// Signal handling for clean exit
void cleanup_and_exit(int sig) {
    restore_terminal();
    exit_alternate_screen();
    restore_cursor_position();
    exit(0);
}

// Function prototypes
int start_server();
int start_client(int argc, char *argv[]);
int create_session(const char *name);
int attach_session(int session_id, int client_fd);
int detach_session(int session_id);
void list_sessions(int client_fd);
void handle_client_message(int client_fd, message_t *msg);
void cleanup_session(int session_id);
int add_client_to_session(int session_id, int client_fd);
void remove_client_from_session(int session_id, int client_fd);
int find_client_session(int client_fd);
int setup_terminal();
void restore_terminal();
void enter_alternate_screen();
void exit_alternate_screen();
void save_cursor_position();
void restore_cursor_position();
void handle_winch(int sig);
void update_session_window_size(int session_id);
int get_terminal_size(int *rows, int *cols);

// Terminal state
struct termios orig_termios;
int raw_mode = 0;
int alternate_screen_active = 0;

int main(int argc, char *argv[]) {
    if (argc == 1) {
        // No arguments - start server mode
        return start_server();
    } else {
        // Arguments provided - client mode
        return start_client(argc, argv);
    }
}

int start_server() {
    struct sockaddr_un addr;
    int client_fd;
    message_t msg;
    fd_set read_fds;
    int max_fd;
    
    printf("Starting terminal multiplexer server...\n");
    
    // Create socket
    server_socket = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_socket == -1) {
        perror("socket");
        return 1;
    }
    
    // Setup address
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
    
    // Remove existing socket file
    unlink(SOCKET_PATH);
    
    // Bind socket
    if (bind(server_socket, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        perror("bind");
        return 1;
    }
    
    // Listen for connections
    if (listen(server_socket, 5) == -1) {
        perror("listen");
        return 1;
    }
    
    printf("Server listening on %s\n", SOCKET_PATH);
    
    // Main server loop
    while (1) {
        FD_ZERO(&read_fds);
        FD_SET(server_socket, &read_fds);
        max_fd = server_socket;
        
        // Add active session master fds and client fds
        for (int i = 0; i < session_count; i++) {
            if (sessions[i].active && sessions[i].master_fd != -1) {
                FD_SET(sessions[i].master_fd, &read_fds);
                if (sessions[i].master_fd > max_fd) {
                    max_fd = sessions[i].master_fd;
                }
            }
            
            // Add all client fds for this session
            for (int j = 0; j < sessions[i].client_count; j++) {
                if (sessions[i].client_fds[j] != -1) {
                    FD_SET(sessions[i].client_fds[j], &read_fds);
                    if (sessions[i].client_fds[j] > max_fd) {
                        max_fd = sessions[i].client_fds[j];
                    }
                }
            }
        }
        
        if (select(max_fd + 1, &read_fds, NULL, NULL, NULL) == -1) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        
        // Handle new client connections
        if (FD_ISSET(server_socket, &read_fds)) {
            client_fd = accept(server_socket, NULL, NULL);
            if (client_fd != -1) {
                printf("New client connected (fd=%d)\n", client_fd);
                
                // Read initial message from client
                message_t msg;
                if (recv(client_fd, &msg, sizeof(msg), 0) == sizeof(msg)) {
                    handle_client_message(client_fd, &msg);
                } else {
                    close(client_fd);
                }
            }
        }
        
        // Handle session I/O and client messages
        for (int i = 0; i < session_count; i++) {
            // Handle output from shell to ALL attached clients
            if (sessions[i].active && sessions[i].master_fd != -1 && 
                FD_ISSET(sessions[i].master_fd, &read_fds)) {
                
                char buffer[BUFFER_SIZE];
                ssize_t bytes = read(sessions[i].master_fd, buffer, sizeof(buffer) - 1);
                
                if (bytes > 0) {
                    // Broadcast output to ALL attached clients
                    message_t data_msg = {0};
                    data_msg.type = MSG_DATA;
                    data_msg.session_id = i;
                    data_msg.data_len = bytes;
                    memcpy(data_msg.data, buffer, bytes);
                    
                    // Send to all clients attached to this session
                    for (int j = 0; j < sessions[i].client_count; j++) {
                        if (sessions[i].client_fds[j] != -1) {
                            if (send(sessions[i].client_fds[j], &data_msg, sizeof(data_msg), 0) == -1) {
                                // Client disconnected, remove it
                                printf("Client %d disconnected from session %d\n", sessions[i].client_fds[j], i);
                                close(sessions[i].client_fds[j]);
                                remove_client_from_session(i, sessions[i].client_fds[j]);
                                j--; // Adjust index since array shifted
                            }
                        }
                    }
                } else if (bytes == 0 || (bytes == -1 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    // Shell process died or error
                    printf("Session %d shell died\n", i);
                    cleanup_session(i);
                }
            }
            
            // Handle messages from ALL attached clients
            for (int j = 0; j < sessions[i].client_count; j++) {
                if (sessions[i].client_fds[j] != -1 && FD_ISSET(sessions[i].client_fds[j], &read_fds)) {
                    message_t msg;
                    ssize_t bytes = recv(sessions[i].client_fds[j], &msg, sizeof(msg), 0);
                    if (bytes == sizeof(msg)) {
                        if (msg.type == MSG_DATA) {
                            // Forward input to shell (input from any client goes to shell)
                            if (write(sessions[i].master_fd, msg.data, msg.data_len) == -1) {
                                perror("write to master_fd");
                            }
                            
                            // Optional: Echo input to OTHER clients so they see what was typed
                            // This makes it behave more like a shared terminal
                            message_t echo_msg = msg;
                            for (int k = 0; k < sessions[i].client_count; k++) {
                                if (k != j && sessions[i].client_fds[k] != -1) {
                                    // Send input echo to other clients (optional)
                                    // Uncomment the next line if you want to see each other's typing
                                    // send(sessions[i].client_fds[k], &echo_msg, sizeof(echo_msg), 0);
                                }
                            }
                        } else {
                            handle_client_message(sessions[i].client_fds[j], &msg);
                        }
                    } else {
                        // Client disconnected
                        printf("Client %d disconnected from session %d\n", sessions[i].client_fds[j], i);
                        close(sessions[i].client_fds[j]);
                        remove_client_from_session(i, sessions[i].client_fds[j]);
                        j--; // Adjust index since array shifted
                    }
                }
            }
        }
    }
    
    return 0;
}

int start_client(int argc, char *argv[]) {
    struct sockaddr_un addr;
    int sock;
    message_t msg;
    fd_set read_fds;
    char input_buffer[BUFFER_SIZE];
    
    // Connect to server
    sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock == -1) {
        perror("socket");
        return 1;
    }
    
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
    
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) == -1) {
        perror("connect");
        printf("Is the server running? Start with no arguments to run server.\n");
        return 1;
    }
    
    // Parse command line arguments
    if (argc >= 2) {
        if (strcmp(argv[1], "new") == 0) {
            // Create new session
            msg.type = MSG_CREATE_SESSION;
            if (argc >= 3) {
                strncpy(msg.session_name, argv[2], sizeof(msg.session_name) - 1);
            } else {
                snprintf(msg.session_name, sizeof(msg.session_name), "session_%d", getpid());
            }
            
        } else if (strcmp(argv[1], "attach") == 0) {
            // Attach to session
            msg.type = MSG_ATTACH_SESSION;
            if (argc >= 3) {
                msg.session_id = atoi(argv[2]);
            } else {
                msg.session_id = 0; // Attach to first session
            }
            
        } else if (strcmp(argv[1], "list") == 0) {
            // List sessions
            msg.type = MSG_LIST_SESSIONS;
            send(sock, &msg, sizeof(msg), 0);
            
            // Wait for response
            if (recv(sock, &msg, sizeof(msg), 0) == sizeof(msg)) {
                printf("%s\n", msg.data);
            }
            close(sock);
            return 0;
            
        } else {
            printf("Usage:\n");
            printf("  %s            - start server\n", argv[0]);
            printf("  %s new [name] - create new session\n", argv[0]);
            printf("  %s attach [id] - attach to session\n", argv[0]);
            printf("  %s list       - list sessions\n", argv[0]);
            return 1;
        }
    } else {
        printf("Usage: %s {new|attach|list} [args...]\n", argv[0]);
        return 1;
    }
    
    // Send initial message
    send(sock, &msg, sizeof(msg), 0);
    
    // Wait for response
    if (recv(sock, &msg, sizeof(msg), 0) != sizeof(msg)) {
        printf("Failed to get response from server\n");
        return 1;
    }
    
    if (msg.type == MSG_ERROR) {
        printf("Error: %s\n", msg.data);
        return 1;
    }
    
    if (msg.type == MSG_SUCCESS && (argv[1][0] == 'n' || argv[1][0] == 'a')) {
        // Setup signal handlers for clean exit and window resize
        signal(SIGINT, cleanup_and_exit);   // Ctrl+C
        signal(SIGTERM, cleanup_and_exit);  // Terminate signal
        signal(SIGHUP, cleanup_and_exit);   // Hangup signal
        signal(SIGWINCH, handle_winch);     // Window resize signal
        
        // Store current session for WINCH handler
        current_attached_session = (argv[1][0] == 'n') ? msg.session_id : 
                                  (argc >= 3 ? atoi(argv[2]) : 0);
        
        // Save terminal state and enter alternate screen
        save_cursor_position();
        enter_alternate_screen();
        
        // Send initial window size to session
        int rows, cols;
        if (get_terminal_size(&rows, &cols) == 0) {
            message_t resize_msg = {0};
            resize_msg.type = MSG_RESIZE;
            resize_msg.rows = rows;
            resize_msg.cols = cols;
            send(sock, &resize_msg, sizeof(resize_msg), 0);
        }
        
        // Enter interactive mode for new/attach
        printf("Attached to session. Press Ctrl+D to detach.\n");
        fflush(stdout);
        
        if (setup_terminal() != 0) {
            return 1;
        }
        
        // Main client loop - handle I/O
        while (1) {
            FD_ZERO(&read_fds);
            FD_SET(STDIN_FILENO, &read_fds);
            FD_SET(sock, &read_fds);
            
            int max_fd = (sock > STDIN_FILENO) ? sock : STDIN_FILENO;
            
            if (select(max_fd + 1, &read_fds, NULL, NULL, NULL) == -1) {
                if (errno == EINTR) continue;
                break;
            }
            
            // Handle input from user
            if (FD_ISSET(STDIN_FILENO, &read_fds)) {
                ssize_t bytes = read(STDIN_FILENO, input_buffer, sizeof(input_buffer) - 1);
                if (bytes > 0) {
                    // Check for detach sequence (Ctrl+D)
                    if (bytes == 1 && input_buffer[0] == 4) { // Ctrl+D
                        message_t detach_msg = {0};
                        detach_msg.type = MSG_DETACH_SESSION;
                        send(sock, &detach_msg, sizeof(detach_msg), 0);
                        printf("\nDetaching...\n");
                        fflush(stdout);
                        break;
                    }
                    
                    // Forward input to server
                    message_t input_msg = {0};
                    input_msg.type = MSG_DATA;
                    input_msg.data_len = bytes;
                    memcpy(input_msg.data, input_buffer, bytes);
                    
                    if (send(sock, &input_msg, sizeof(input_msg), 0) == -1) {
                        perror("send");
                        break;
                    }
                } else if (bytes == 0) {
                    // EOF
                    break;
                }
            }
            
            // Handle output from server
            if (FD_ISSET(sock, &read_fds)) {
                message_t recv_msg;
                ssize_t bytes = recv(sock, &recv_msg, sizeof(recv_msg), 0);
                if (bytes == sizeof(recv_msg)) {
                    if (recv_msg.type == MSG_DATA) {
                        if (write(STDOUT_FILENO, recv_msg.data, recv_msg.data_len) == -1) {
                            perror("write to stdout");
                        }
                    }
                } else {
                    // Server disconnected
                    printf("\nServer disconnected.\n");
                    break; 
                }
            }
        }
        
        // Restore terminal state before exiting
        restore_terminal();
        exit_alternate_screen();
        restore_cursor_position();
    }
    
    close(sock);
    return 0;
}

int create_session(const char *name) {
    if (session_count >= MAX_SESSIONS) {
        return -1;
    }
    
    int master_fd, slave_fd;
    pid_t pid;
    
    // Create new pty pair
    if (openpty(&master_fd, &slave_fd, NULL, NULL, NULL) == -1) {
        perror("openpty");
        return -1;
    }
    
    // Fork and exec shell
    pid = fork();
    if (pid == -1) {
        close(master_fd);
        close(slave_fd);
        return -1;
    }
    
    if (pid == 0) {
        // Child process - setup slave pty and exec shell
        close(master_fd);  // Child doesn't need master side
        
        // Create new session
        if (setsid() == -1) {
            perror("setsid");
            exit(1);
        }
        
        // Make slave side our controlling terminal
        if (ioctl(slave_fd, TIOCSCTTY, 0) == -1) {
            perror("ioctl TIOCSCTTY");
            exit(1);
        }
        
        // Redirect stdin, stdout, stderr to slave pty
        if (dup2(slave_fd, STDIN_FILENO) == -1 ||
            dup2(slave_fd, STDOUT_FILENO) == -1 ||
            dup2(slave_fd, STDERR_FILENO) == -1) {
            perror("dup2");
            exit(1);
        }
        
        if (slave_fd > STDERR_FILENO) {
            close(slave_fd);
        }
        
        // Set environment variables
        setenv("TERM", "xterm", 1);
        
        // Execute shell
        execl("/bin/bash", "bash", "-l", NULL);
        perror("execl");
        exit(1);
    }
    
    // Parent process - setup session
    close(slave_fd);  // Parent doesn't need slave side
    
    sessions[session_count].id = session_count;
    strncpy(sessions[session_count].name, name, sizeof(sessions[session_count].name) - 1);
    sessions[session_count].shell_pid = pid;
    sessions[session_count].master_fd = master_fd;
    
    // Initialize client array
    for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
        sessions[session_count].client_fds[i] = -1;
    }
    sessions[session_count].client_count = 0;
    sessions[session_count].active = 1;
    
    // Set default window size from current terminal
    int rows, cols;
    if (get_terminal_size(&rows, &cols) == 0) {
        sessions[session_count].ws.ws_row = rows;
        sessions[session_count].ws.ws_col = cols;
    } else {
        sessions[session_count].ws.ws_row = 24;
        sessions[session_count].ws.ws_col = 80;
    }
    
    sessions[session_count].ws.ws_xpixel = 0;
    sessions[session_count].ws.ws_ypixel = 0;
    ioctl(master_fd, TIOCSWINSZ, &sessions[session_count].ws);
    
    printf("Created session %d: %s (pid=%d, master_fd=%d)\n", 
           session_count, name, pid, master_fd);
    
    return session_count++;
}

void handle_client_message(int client_fd, message_t *msg) {
    message_t response = {0};
    
    switch (msg->type) {
        case MSG_CREATE_SESSION: {
            int session_id = create_session(msg->session_name);
            if (session_id != -1) {
                if (add_client_to_session(session_id, client_fd) == 0) {
                    response.type = MSG_SUCCESS;
                    response.session_id = session_id;
                    snprintf(response.data, sizeof(response.data), "Created session %d: %s", 
                            session_id, msg->session_name);
                    printf("Client %d attached to new session %d\n", client_fd, session_id);
                } else {
                    response.type = MSG_ERROR;
                    strcpy(response.data, "Failed to attach to new session");
                }
            } else {
                response.type = MSG_ERROR;
                strcpy(response.data, "Failed to create session");
            }
            send(client_fd, &response, sizeof(response), 0);
            break;
        }
        
        case MSG_ATTACH_SESSION: {
            if (msg->session_id < session_count && sessions[msg->session_id].active) {
                if (add_client_to_session(msg->session_id, client_fd) == 0) {
                    response.type = MSG_SUCCESS;
                    response.session_id = msg->session_id;
                    snprintf(response.data, sizeof(response.data), "Attached to session %d (%d clients)", 
                             msg->session_id, sessions[msg->session_id].client_count);
                    printf("Client %d attached to session %d (%d total clients)\n", 
                           client_fd, msg->session_id, sessions[msg->session_id].client_count);
                } else {
                    response.type = MSG_ERROR;
                    strcpy(response.data, "Session full or attach failed");
                }
            } else {
                response.type = MSG_ERROR;
                strcpy(response.data, "Session not found");
            }
            send(client_fd, &response, sizeof(response), 0);
            break;
        }
        
        case MSG_RESIZE: {
            // Find which session this client belongs to and update window size
            for (int i = 0; i < session_count; i++) {
                for (int j = 0; j < sessions[i].client_count; j++) {
                    if (sessions[i].client_fds[j] == client_fd && sessions[i].active) {
                        sessions[i].ws.ws_row = msg->rows;
                        sessions[i].ws.ws_col = msg->cols;
                        sessions[i].ws.ws_xpixel = 0;
                        sessions[i].ws.ws_ypixel = 0;
                        
                        if (ioctl(sessions[i].master_fd, TIOCSWINSZ, &sessions[i].ws) == -1) {
                            perror("ioctl TIOCSWINSZ");
                        } else {
                            printf("Updated session %d window size to %dx%d\n", 
                                   i, msg->cols, msg->rows);
                        }
                        return; // Don't send response for resize messages
                    }
                }
            }
            printf("Warning: Resize from unattached client %d\n", client_fd);
            break;
        }
        
        case MSG_DATA: {
            // This should not happen here anymore, data is handled in main loop
            printf("Warning: MSG_DATA received in handle_client_message\n");
            break;
        }
        
        case MSG_DETACH_SESSION: {
            int session_id = find_client_session(client_fd);
            if (session_id != -1) {
                printf("Client %d detached from session %d\n", client_fd, session_id);
                remove_client_from_session(session_id, client_fd);
                close(client_fd);
            }
            return; // Don't send response
        }
        
        case MSG_LIST_SESSIONS: {
            response.type = MSG_SUCCESS;
            char *ptr = response.data;
            int remaining = sizeof(response.data) - 1;
            
            ptr += snprintf(ptr, remaining, "Active sessions:\n");
            remaining = sizeof(response.data) - (ptr - response.data) - 1;
            
            for (int i = 0; i < session_count; i++) {
                if (sessions[i].active) {
                    int written = snprintf(ptr, remaining, "  %d: %s (%d clients)\n", 
                                         i, sessions[i].name, sessions[i].client_count);
                    ptr += written;
                    remaining -= written;
                    if (remaining <= 0) break;
                }
            }
            send(client_fd, &response, sizeof(response), 0);
            close(client_fd);  // Close connection after listing
            break;
        }
        
        default:
            printf("Unknown message type %d from client %d\n", msg->type, client_fd);
            break;
    }
}

void cleanup_session(int session_id) {
    if (session_id < 0 || session_id >= session_count) return;
    
    sessions[session_id].active = 0;
    
    if (sessions[session_id].master_fd != -1) {
        close(sessions[session_id].master_fd);
        sessions[session_id].master_fd = -1;
    }
    
    // Close all client connections
    for (int i = 0; i < sessions[session_id].client_count; i++) {
        if (sessions[session_id].client_fds[i] != -1) {
            close(sessions[session_id].client_fds[i]);
            sessions[session_id].client_fds[i] = -1;
        }
    }
    sessions[session_id].client_count = 0;
    
    if (sessions[session_id].shell_pid != -1) {
        kill(sessions[session_id].shell_pid, SIGTERM);
        waitpid(sessions[session_id].shell_pid, NULL, 0);
        sessions[session_id].shell_pid = -1;
    }
}

int add_client_to_session(int session_id, int client_fd) {
    if (session_id < 0 || session_id >= session_count || !sessions[session_id].active) {
        return -1;
    }
    
    if (sessions[session_id].client_count >= MAX_CLIENTS_PER_SESSION) {
        return -1; // Session full
    }
    
    // Find empty slot
    for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
        if (sessions[session_id].client_fds[i] == -1) {
            sessions[session_id].client_fds[i] = client_fd;
            sessions[session_id].client_count++;
            return 0;
        }
    }
    
    return -1; // No empty slot found
}

void remove_client_from_session(int session_id, int client_fd) {
    if (session_id < 0 || session_id >= session_count) return;
    
    for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
        if (sessions[session_id].client_fds[i] == client_fd) {
            sessions[session_id].client_fds[i] = -1;
            sessions[session_id].client_count--;
            
            // Shift remaining clients down to fill gap
            for (int j = i; j < MAX_CLIENTS_PER_SESSION - 1; j++) {
                sessions[session_id].client_fds[j] = sessions[session_id].client_fds[j + 1];
                if (sessions[session_id].client_fds[j] == -1) break;
            }
            sessions[session_id].client_fds[MAX_CLIENTS_PER_SESSION - 1] = -1;
            break;
        }
    }
}

int find_client_session(int client_fd) {
    for (int i = 0; i < session_count; i++) {
        for (int j = 0; j < sessions[i].client_count; j++) {
            if (sessions[i].client_fds[j] == client_fd) {
                return i;
            }
        }
    }
    return -1; // Not found
}

int setup_terminal() {
    if (tcgetattr(STDIN_FILENO, &orig_termios) == -1) {
        perror("tcgetattr");
        return -1;
    }
    
    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_cflag &= ~(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_oflag &= ~(OPOST);
    
    // Set minimum characters and timeout for read
    raw.c_cc[VMIN] = 1;   // Minimum characters to read
    raw.c_cc[VTIME] = 0;  // Timeout in deciseconds
    
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        perror("tcsetattr");
        return -1;
    }
    
    raw_mode = 1;
    return 0;
}

void restore_terminal() {
    if (raw_mode) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
        raw_mode = 0;
    }
}

void enter_alternate_screen() {
    // Switch to alternate screen buffer
    printf("\033[?1049h");  // Save screen and switch to alternate buffer
    fflush(stdout);
    alternate_screen_active = 1;
    
    // Clear the alternate screen and enable line wrapping
    printf("\033[2J\033[H");  // Clear screen and move cursor to home
    printf("\033[?7h");       // Enable line wrapping
    fflush(stdout);
}

void exit_alternate_screen() {
    if (alternate_screen_active) {
        // Switch back to main screen buffer
        printf("\033[?1049l");  // Restore screen and switch back to main buffer
        fflush(stdout);
        alternate_screen_active = 0;
    }
}

void save_cursor_position() {
    // Save cursor position (this is automatically handled by alternate screen)
    printf("\033[s");  // Save cursor position (backup method)
    fflush(stdout);
}

void restore_cursor_position() {
    // Restore cursor position (this is automatically handled by alternate screen)
    printf("\033[u");  // Restore cursor position (backup method)
    fflush(stdout);
}

int get_terminal_size(int *rows, int *cols) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == -1) {
        return -1;
    }
    *rows = ws.ws_row;
    *cols = ws.ws_col;
    return 0;
}

void handle_winch(int sig) {
    (void)sig; // Suppress unused parameter warning
    
    if (current_attached_session == -1) return;
    
    int rows, cols;
    if (get_terminal_size(&rows, &cols) == 0) {
        // Create a socket to send resize message to server
        struct sockaddr_un addr;
        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock == -1) return;
        
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);
        
        if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            message_t resize_msg = {0};
            resize_msg.type = MSG_RESIZE;
            resize_msg.session_id = current_attached_session;
            resize_msg.rows = rows;
            resize_msg.cols = cols;
            
            send(sock, &resize_msg, sizeof(resize_msg), 0);
        }
        close(sock);
    }
}

void update_session_window_size(int session_id) {
    if (session_id < 0 || session_id >= session_count || !sessions[session_id].active) {
        return;
    }
    
    int rows, cols;
    if (get_terminal_size(&rows, &cols) == 0) {
        sessions[session_id].ws.ws_row = rows;
        sessions[session_id].ws.ws_col = cols;
        sessions[session_id].ws.ws_xpixel = 0;
        sessions[session_id].ws.ws_ypixel = 0;
        ioctl(sessions[session_id].master_fd, TIOCSWINSZ, &sessions[session_id].ws);
    }
}
