#include <errno.h>
#include <pty.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define MAX_SESSIONS 16
#define MAX_SESSION_NAME 64
#define MAX_CLIENTS_PER_SESSION 8
#define SOCKET_PATH "/tmp/tmux_socket"
#define BUFFER_SIZE 1024

// Screen buffer management
#define MAX_SCREEN_ROWS 200
#define MAX_SCREEN_COLS 200
#define SCROLLBACK_LINES 1000

// Message types between client and server
typedef enum {
  MSG_CREATE_SESSION,
  MSG_ATTACH_SESSION,
  MSG_DETACH_SESSION,
  MSG_LIST_SESSIONS,
  MSG_DATA,
  MSG_RESIZE,
  MSG_SCREEN_DUMP,    // Request current screen content
  MSG_SWITCH_SESSION, // New message type for session switching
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

// Screen cell structure to hold character and attributes
typedef struct {
  char ch;
  unsigned char attr; // Color/style attributes
} screen_cell_t;

// Screen buffer structure
typedef struct {
  screen_cell_t cells[MAX_SCREEN_ROWS][MAX_SCREEN_COLS];
  int cursor_row, cursor_col;
  int screen_rows, screen_cols;
  int scroll_top, scroll_bottom;
  int dirty; // Flag to indicate screen changed

  // Scrollback buffer for history
  screen_cell_t scrollback[SCROLLBACK_LINES][MAX_SCREEN_COLS];
  int scrollback_count;
  int scrollback_pos;
} screen_buffer_t;

// Session structure with enhanced screen management
typedef struct {
  int id;
  char name[MAX_SESSION_NAME];
  pid_t shell_pid;
  int master_fd;
  int client_fds[MAX_CLIENTS_PER_SESSION];
  int client_count;
  int active;
  struct winsize ws;

  // Screen buffer management
  screen_buffer_t screen;
  char raw_output_buffer[BUFFER_SIZE * 10]; // Buffer to collect output
  int raw_output_len;

  // Terminal state
  int in_escape_sequence;
  char escape_buffer[64];
  int escape_len;
} session_t;

// Global state
session_t sessions[MAX_SESSIONS];
int session_count = 0;
int server_socket = -1;
int current_attached_session = -1;

// Client-side session switching state
int command_mode = 0;   // 0 = normal mode, 1 = waiting for command after Ctrl+B
int client_socket = -1; // Global socket for session switching

// Function prototypes
int start_server();
int start_client(int argc, char *argv[]);
int create_session(const char *name);
void handle_client_message(int client_fd, message_t *msg);
void cleanup_session(int session_id);
int add_client_to_session(int session_id, int client_fd);
void remove_client_from_session(int session_id, int client_fd);
int find_client_session(int client_fd);

// Screen buffer management
void init_screen_buffer(screen_buffer_t *screen, int rows, int cols);
void process_output_data(int session_id, const char *data, int len);
void handle_escape_sequence(int session_id, const char *seq);
void put_char_at_cursor(screen_buffer_t *screen, char ch);
void move_cursor(screen_buffer_t *screen, int row, int col);
void clear_screen(screen_buffer_t *screen);
void scroll_up(screen_buffer_t *screen, int lines);
void send_screen_dump_to_client(int session_id, int client_fd);
char *serialize_screen_content(int session_id, int *content_len);

// Terminal management
int setup_terminal();
void restore_terminal();
void enter_alternate_screen();
void exit_alternate_screen();
void save_cursor_position();
void restore_cursor_position();
void handle_winch(int sig);
int get_terminal_size(int *rows, int *cols);
void cleanup_and_exit();

// Session switching functions
void switch_to_session(int target_session_id);
void show_session_status();

// Terminal state
struct termios orig_termios;
int raw_mode = 0;
int alternate_screen_active = 0;

int main(int argc, char *argv[]) {
  if (argc == 1) {
    return start_server();
  } else {
    return start_client(argc, argv);
  }
}

int start_server() {
  struct sockaddr_un addr;
  int client_fd;
  fd_set read_fds;
  int max_fd;

  printf("Starting enhanced terminal multiplexer server...\n");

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

  unlink(SOCKET_PATH);

  if (bind(server_socket, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
    perror("bind");
    return 1;
  }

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
      if (errno == EINTR)
        continue;
      perror("select");
      break;
    }

    // Handle new client connections
    if (FD_ISSET(server_socket, &read_fds)) {
      client_fd = accept(server_socket, NULL, NULL);
      if (client_fd != -1) {
        printf("New client connected (fd=%d)\n", client_fd);

        message_t msg;
        if (recv(client_fd, &msg, sizeof(msg), 0) == sizeof(msg)) {
          handle_client_message(client_fd, &msg);
        } else {
          close(client_fd);
        }
      }
    }

    // Handle session I/O
    for (int i = 0; i < session_count; i++) {
      // Handle output from shell
      if (sessions[i].active && sessions[i].master_fd != -1 &&
          FD_ISSET(sessions[i].master_fd, &read_fds)) {

        char buffer[BUFFER_SIZE];
        ssize_t bytes = read(sessions[i].master_fd, buffer, sizeof(buffer) - 1);

        if (bytes > 0) {
          // Process the output and update screen buffer
          process_output_data(i, buffer, bytes);

          // Broadcast output to ALL attached clients
          message_t data_msg = {0};
          data_msg.type = MSG_DATA;
          data_msg.session_id = i;
          data_msg.data_len = bytes;
          memcpy(data_msg.data, buffer, bytes);

          for (int j = 0; j < sessions[i].client_count; j++) {
            if (sessions[i].client_fds[j] != -1) {
              if (send(sessions[i].client_fds[j], &data_msg, sizeof(data_msg),
                       0) == -1) {
                printf("Client %d disconnected from session %d\n",
                       sessions[i].client_fds[j], i);
                close(sessions[i].client_fds[j]);
                remove_client_from_session(i, sessions[i].client_fds[j]);
                j--;
              }
            }
          }
        } else if (bytes == 0 ||
                   (bytes == -1 && errno != EAGAIN && errno != EWOULDBLOCK)) {
          printf("Session %d shell died\n", i);
          cleanup_session(i);
        }
      }

      // Handle messages from clients
      for (int j = 0; j < sessions[i].client_count; j++) {
        if (sessions[i].client_fds[j] != -1 &&
            FD_ISSET(sessions[i].client_fds[j], &read_fds)) {
          message_t msg;
          ssize_t bytes = recv(sessions[i].client_fds[j], &msg, sizeof(msg), 0);
          if (bytes == sizeof(msg)) {
            if (msg.type == MSG_DATA) {
              // Forward input to shell
              if (write(sessions[i].master_fd, msg.data, msg.data_len) == -1) {
                perror("write to master_fd");
              }
            } else {
              handle_client_message(sessions[i].client_fds[j], &msg);
            }
          } else {
            printf("Client %d disconnected from session %d\n",
                   sessions[i].client_fds[j], i);
            close(sessions[i].client_fds[j]);
            remove_client_from_session(i, sessions[i].client_fds[j]);
            j--;
          }
        }
      }
    }
  }

  return 0;
}

void init_screen_buffer(screen_buffer_t *screen, int rows, int cols) {
  screen->screen_rows = rows;
  screen->screen_cols = cols;
  screen->cursor_row = 0;
  screen->cursor_col = 0;
  screen->scroll_top = 0;
  screen->scroll_bottom = rows - 1;
  screen->dirty = 0;
  screen->scrollback_count = 0;
  screen->scrollback_pos = 0;

  // Initialize screen with spaces
  for (int r = 0; r < MAX_SCREEN_ROWS; r++) {
    for (int c = 0; c < MAX_SCREEN_COLS; c++) {
      screen->cells[r][c].ch = ' ';
      screen->cells[r][c].attr = 0;
    }
  }

  // Initialize scrollback buffer
  for (int r = 0; r < SCROLLBACK_LINES; r++) {
    for (int c = 0; c < MAX_SCREEN_COLS; c++) {
      screen->scrollback[r][c].ch = ' ';
      screen->scrollback[r][c].attr = 0;
    }
  }
}

void process_output_data(int session_id, const char *data, int len) {
  if (session_id < 0 || session_id >= session_count)
    return;

  session_t *session = &sessions[session_id];
  screen_buffer_t *screen = &session->screen;

  for (int i = 0; i < len; i++) {
    char ch = data[i];

    if (session->in_escape_sequence) {
      // Collecting escape sequence
      if (session->escape_len < (int)sizeof(session->escape_buffer) - 1) {
        session->escape_buffer[session->escape_len++] = ch;
        session->escape_buffer[session->escape_len] = '\0';
      }

      // Check if escape sequence is complete
      if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '~' ||
          ch == '@') {
        handle_escape_sequence(session_id, session->escape_buffer);
        session->in_escape_sequence = 0;
        session->escape_len = 0;
      }
    } else {
      switch (ch) {
      case '\033': // ESC - start of escape sequence
        session->in_escape_sequence = 1;
        session->escape_len = 0;
        session->escape_buffer[0] = ch;
        session->escape_buffer[1] = '\0';
        session->escape_len = 1;
        break;

      case '\n': // Line feed
        screen->cursor_row++;
        if (screen->cursor_row >= screen->screen_rows) {
          scroll_up(screen, 1);
          screen->cursor_row = screen->screen_rows - 1;
        }
        break;

      case '\r': // Carriage return
        screen->cursor_col = 0;
        break;

      case '\b': // Backspace
        if (screen->cursor_col > 0) {
          screen->cursor_col--;
        }
        break;

      case '\t': // Tab
        screen->cursor_col = (screen->cursor_col + 8) & ~7;
        if (screen->cursor_col >= screen->screen_cols) {
          screen->cursor_col = screen->screen_cols - 1;
        }
        break;

      default:
        if (ch >= 32 && ch <= 126) { // Printable character
          put_char_at_cursor(screen, ch);
        }
        break;
      }
    }
  }

  screen->dirty = 1;
}

void handle_escape_sequence(int session_id, const char *seq) {
  session_t *session = &sessions[session_id];
  screen_buffer_t *screen = &session->screen;

  if (strncmp(seq, "\033[", 2) != 0)
    return;

  const char *params = seq + 2;
  char *endptr;

  // Parse common ANSI escape sequences
  if (strstr(params, "H") || strstr(params, "f")) {
    // Cursor position
    int row = 1, col = 1;
    if (strlen(params) > 1) {
      row = strtol(params, &endptr, 10);
      if (*endptr == ';') {
        col = strtol(endptr + 1, NULL, 10);
      }
    }
    move_cursor(screen, row - 1, col - 1);
  } else if (strstr(params, "J")) {
    // Clear screen
    int mode;
    if (strlen(params) > 1) {
      mode = strtol(params, NULL, 10);
    }
    if (mode == 2) {
      clear_screen(screen);
      move_cursor(screen, 0, 0);
    }
  } else if (strstr(params, "K")) {
    // Clear line
    // int mode;
    // if (strlen(params) > 1) {
    //     mode = strtol(params, NULL, 10);
    // }
    // Clear from cursor to end of line
    for (int c = screen->cursor_col; c < screen->screen_cols; c++) {
      screen->cells[screen->cursor_row][c].ch = ' ';
      screen->cells[screen->cursor_row][c].attr = 0;
    }
  } else if (strstr(params, "A")) {
    // Cursor up
    int lines = 1;
    if (strlen(params) > 1) {
      lines = strtol(params, NULL, 10);
    }
    screen->cursor_row =
        (screen->cursor_row - lines < 0) ? 0 : screen->cursor_row - lines;
  } else if (strstr(params, "B")) {
    // Cursor down
    int lines = 1;
    if (strlen(params) > 1) {
      lines = strtol(params, NULL, 10);
    }
    screen->cursor_row = (screen->cursor_row + lines >= screen->screen_rows)
                             ? screen->screen_rows - 1
                             : screen->cursor_row + lines;
  } else if (strstr(params, "C")) {
    // Cursor right
    int cols = 1;
    if (strlen(params) > 1) {
      cols = strtol(params, NULL, 10);
    }
    screen->cursor_col = (screen->cursor_col + cols >= screen->screen_cols)
                             ? screen->screen_cols - 1
                             : screen->cursor_col + cols;
  } else if (strstr(params, "D")) {
    // Cursor left
    int cols = 1;
    if (strlen(params) > 1) {
      cols = strtol(params, NULL, 10);
    }
    screen->cursor_col =
        (screen->cursor_col - cols < 0) ? 0 : screen->cursor_col - cols;
  }
}

void put_char_at_cursor(screen_buffer_t *screen, char ch) {
  if (screen->cursor_row >= 0 && screen->cursor_row < screen->screen_rows &&
      screen->cursor_col >= 0 && screen->cursor_col < screen->screen_cols) {

    screen->cells[screen->cursor_row][screen->cursor_col].ch = ch;
    screen->cells[screen->cursor_row][screen->cursor_col].attr = 0;

    screen->cursor_col++;
    if (screen->cursor_col >= screen->screen_cols) {
      screen->cursor_col = 0;
      screen->cursor_row++;
      if (screen->cursor_row >= screen->screen_rows) {
        scroll_up(screen, 1);
        screen->cursor_row = screen->screen_rows - 1;
      }
    }
  }
}

void move_cursor(screen_buffer_t *screen, int row, int col) {
  screen->cursor_row = (row < 0)                      ? 0
                       : (row >= screen->screen_rows) ? screen->screen_rows - 1
                                                      : row;
  screen->cursor_col = (col < 0)                      ? 0
                       : (col >= screen->screen_cols) ? screen->screen_cols - 1
                                                      : col;
}

void clear_screen(screen_buffer_t *screen) {
  for (int r = 0; r < screen->screen_rows; r++) {
    for (int c = 0; c < screen->screen_cols; c++) {
      screen->cells[r][c].ch = ' ';
      screen->cells[r][c].attr = 0;
    }
  }
}

void scroll_up(screen_buffer_t *screen, int lines) {
  // Move top line to scrollback buffer
  if (screen->scrollback_count < SCROLLBACK_LINES) {
    for (int c = 0; c < screen->screen_cols; c++) {
      screen->scrollback[screen->scrollback_count][c] = screen->cells[0][c];
    }
    screen->scrollback_count++;
  } else {
    // Shift scrollback buffer up
    for (int r = 0; r < SCROLLBACK_LINES - 1; r++) {
      for (int c = 0; c < screen->screen_cols; c++) {
        screen->scrollback[r][c] = screen->scrollback[r + 1][c];
      }
    }
    // Add new line at end
    for (int c = 0; c < screen->screen_cols; c++) {
      screen->scrollback[SCROLLBACK_LINES - 1][c] = screen->cells[0][c];
    }
  }

  // Shift screen content up
  for (int r = 0; r < screen->screen_rows - lines; r++) {
    for (int c = 0; c < screen->screen_cols; c++) {
      screen->cells[r][c] = screen->cells[r + lines][c];
    }
  }

  // Clear bottom lines
  for (int r = screen->screen_rows - lines; r < screen->screen_rows; r++) {
    for (int c = 0; c < screen->screen_cols; c++) {
      screen->cells[r][c].ch = ' ';
      screen->cells[r][c].attr = 0;
    }
  }
}

char *serialize_screen_content(int session_id, int *content_len) {
  if (session_id < 0 || session_id >= session_count) {
    *content_len = 0;
    return NULL;
  }

  session_t *session = &sessions[session_id];
  screen_buffer_t *screen = &session->screen;

  // Calculate needed buffer size (screen + cursor positioning)
  int needed_size = (screen->screen_rows * screen->screen_cols) +
                    (screen->screen_rows * 10) + // ANSI sequences per line
                    100; // Extra space for cursor positioning and clear screen

  char *buffer = malloc(needed_size);
  if (!buffer) {
    *content_len = 0;
    return NULL;
  }

  int pos = 0;

  // Clear screen and home cursor
  pos += snprintf(buffer + pos, needed_size - pos, "\033[2J\033[H");

  // Send screen content line by line
  for (int r = 0; r < screen->screen_rows; r++) {
    // Position cursor at start of line
    pos += snprintf(buffer + pos, needed_size - pos, "\033[%d;1H", r + 1);

    // Find last non-space character in line
    int last_char = screen->screen_cols - 1;
    while (last_char >= 0 && screen->cells[r][last_char].ch == ' ') {
      last_char--;
    }

    // Output characters up to last non-space
    for (int c = 0; c <= last_char; c++) {
      if (pos < needed_size - 1) {
        buffer[pos++] = screen->cells[r][c].ch;
      }
    }
  }

  // Position cursor at current location
  pos += snprintf(buffer + pos, needed_size - pos, "\033[%d;%dH",
                  screen->cursor_row + 1, screen->cursor_col + 1);

  buffer[pos] = '\0';
  *content_len = pos;
  return buffer;
}

void send_screen_dump_to_client(int session_id, int client_fd) {
  int content_len;
  char *content = serialize_screen_content(session_id, &content_len);

  if (content) {
    // Send content in chunks if it's too large for one message
    int sent = 0;
    while (sent < content_len) {
      message_t dump_msg = {0};
      dump_msg.type = MSG_SCREEN_DUMP;
      dump_msg.session_id = session_id;

      int chunk_size = (content_len - sent > BUFFER_SIZE - 1)
                           ? BUFFER_SIZE - 1
                           : content_len - sent;

      dump_msg.data_len = chunk_size;
      memcpy(dump_msg.data, content + sent, chunk_size);
      dump_msg.data[chunk_size] = '\0';

      if (send(client_fd, &dump_msg, sizeof(dump_msg), 0) == -1) {
        perror("send screen dump");
        break;
      }

      sent += chunk_size;
    }

    free(content);
  }
}

int create_session(const char *name) {
  if (session_count >= MAX_SESSIONS) {
    return -1;
  }

  int master_fd, slave_fd;
  pid_t pid;

  if (openpty(&master_fd, &slave_fd, NULL, NULL, NULL) == -1) {
    perror("openpty");
    return -1;
  }

  pid = fork();
  if (pid == -1) {
    close(master_fd);
    close(slave_fd);
    return -1;
  }

  if (pid == 0) {
    close(master_fd);

    if (setsid() == -1) {
      perror("setsid");
      exit(1);
    }

    if (ioctl(slave_fd, TIOCSCTTY, 0) == -1) {
      perror("ioctl TIOCSCTTY");
      exit(1);
    }

    if (dup2(slave_fd, STDIN_FILENO) == -1 ||
        dup2(slave_fd, STDOUT_FILENO) == -1 ||
        dup2(slave_fd, STDERR_FILENO) == -1) {
      perror("dup2");
      exit(1);
    }

    if (slave_fd > STDERR_FILENO) {
      close(slave_fd);
    }

    setenv("TERM", "xterm-256color", 1);

    execl("/bin/bash", "bash", "-l", NULL);
    perror("execl");
    exit(1);
  }

  close(slave_fd);

  sessions[session_count].id = session_count;
  strncpy(sessions[session_count].name, name,
          sizeof(sessions[session_count].name) - 1);
  sessions[session_count].shell_pid = pid;
  sessions[session_count].master_fd = master_fd;
  sessions[session_count].client_count = 0;
  sessions[session_count].active = 1;
  sessions[session_count].raw_output_len = 0;
  sessions[session_count].in_escape_sequence = 0;
  sessions[session_count].escape_len = 0;

  for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
    sessions[session_count].client_fds[i] = -1;
  }

  // Initialize screen buffer
  int rows = 24, cols = 80;
  get_terminal_size(&rows, &cols);
  sessions[session_count].ws.ws_row = rows;
  sessions[session_count].ws.ws_col = cols;
  sessions[session_count].ws.ws_xpixel = 0;
  sessions[session_count].ws.ws_ypixel = 0;

  init_screen_buffer(&sessions[session_count].screen, rows, cols);
  ioctl(master_fd, TIOCSWINSZ, &sessions[session_count].ws);

  printf("Created session %d: %s (pid=%d, master_fd=%d, size=%dx%d)\n",
         session_count, name, pid, master_fd, cols, rows);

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
        snprintf(response.data, sizeof(response.data),
                 "Created and attached to session %d: %s", session_id,
                 msg->session_name);
        printf("Client %d attached to new session %d\n", client_fd, session_id);

        // Send response first
        send(client_fd, &response, sizeof(response), 0);

        // Then send initial screen content (empty for new session)
        send_screen_dump_to_client(session_id, client_fd);
        return;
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
        snprintf(response.data, sizeof(response.data),
                 "Attached to session %d (%d clients)", msg->session_id,
                 sessions[msg->session_id].client_count);
        printf("Client %d attached to session %d (%d total clients)\n",
               client_fd, msg->session_id,
               sessions[msg->session_id].client_count);

        // Send response first
        send(client_fd, &response, sizeof(response), 0);

        // Send current screen content to new client
        send_screen_dump_to_client(msg->session_id, client_fd);
        return;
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

  case MSG_SWITCH_SESSION: {
    // Remove client from current session
    int old_session = find_client_session(client_fd);
    if (old_session != -1) {
      remove_client_from_session(old_session, client_fd);
    }

    // Add client to new session
    if (msg->session_id < session_count && sessions[msg->session_id].active) {
      if (add_client_to_session(msg->session_id, client_fd) == 0) {
        response.type = MSG_SUCCESS;
        response.session_id = msg->session_id;
        snprintf(response.data, sizeof(response.data),
                 "Switched to session %d: %s", msg->session_id,
                 sessions[msg->session_id].name);
        printf("Client %d switched from session %d to session %d\n", client_fd,
               old_session, msg->session_id);

        // Send response first
        send(client_fd, &response, sizeof(response), 0);

        // Send current screen content of new session
        send_screen_dump_to_client(msg->session_id, client_fd);
        return;
      } else {
        response.type = MSG_ERROR;
        strcpy(response.data, "Failed to switch to session");
      }
    } else {
      response.type = MSG_ERROR;
      strcpy(response.data, "Target session not found or inactive");
    }
    send(client_fd, &response, sizeof(response), 0);
    break;
  }

  case MSG_RESIZE: {
    for (int i = 0; i < session_count; i++) {
      for (int j = 0; j < sessions[i].client_count; j++) {
        if (sessions[i].client_fds[j] == client_fd && sessions[i].active) {
          sessions[i].ws.ws_row = msg->rows;
          sessions[i].ws.ws_col = msg->cols;
          sessions[i].ws.ws_xpixel = 0;
          sessions[i].ws.ws_ypixel = 0;

          // Update screen buffer size
          sessions[i].screen.screen_rows = msg->rows;
          sessions[i].screen.screen_cols = msg->cols;

          if (ioctl(sessions[i].master_fd, TIOCSWINSZ, &sessions[i].ws) == -1) {
            perror("ioctl TIOCSWINSZ");
          } else {
            printf("Updated session %d window size to %dx%d\n", i, msg->cols,
                   msg->rows);
          }
          return;
        }
      }
    }
    printf("Warning: Resize from unattached client %d\n", client_fd);
    break;
  }

  case MSG_DATA: {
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
    return;
  }

  case MSG_LIST_SESSIONS: {
    response.type = MSG_SUCCESS;
    char *ptr = response.data;
    int remaining = sizeof(response.data) - 1;

    ptr += snprintf(ptr, remaining, "Active sessions:\n");
    remaining = sizeof(response.data) - (ptr - response.data) - 1;

    for (int i = 0; i < session_count; i++) {
      if (sessions[i].active) {
        int written = snprintf(
            ptr, remaining, "  %d: %s (%d clients) [%dx%d]\n", i,
            sessions[i].name, sessions[i].client_count,
            sessions[i].screen.screen_cols, sessions[i].screen.screen_rows);
        ptr += written;
        remaining -= written;
        if (remaining <= 0)
          break;
      }
    }
    send(client_fd, &response, sizeof(response), 0);
    close(client_fd);
    break;
  }

  default:
    printf("Unknown message type %d from client %d\n", msg->type, client_fd);
    break;
  }
}

void switch_to_session(int target_session_id) {
  // Client side doesn't have session info, so just send the request
  // Server will validate and respond with success/error
  message_t switch_msg = {0};
  switch_msg.type = MSG_SWITCH_SESSION;
  switch_msg.session_id = target_session_id;

  if (send(client_socket, &switch_msg, sizeof(switch_msg), 0) == -1) {
    perror("send switch session");
    return;
  }

  // Don't update current_attached_session here - wait for server response
}

void show_session_status() {
  printf("\033[2J\033[H"); // Clear screen and move to top
  printf("\033[33m=== Session Status ===\033[0m\r\n");
  printf("Current session: %d\r\n", current_attached_session);
  printf("Available sessions:\r\n");

  // We can't easily get the session list from client side without more complex
  // communication For now, just show the basic info
  printf("  Press Ctrl+B followed by:\r\n");
  printf("    1 - Switch to session 0\r\n");
  printf("    2 - Switch to session 1\r\n");
  printf("    3 - Switch to session 2\r\n");
  printf("    4 - Switch to session 3\r\n");
  printf("    s - Show this status\r\n");
  printf("    d - Detach from current session\r\n");
  printf("\r\n\033[90m[Press any key to return to session]\033[0m");

  // Wait for a key press
  char c;
  if (read(STDIN_FILENO, &c, 1) > 0) {
    // Clear screen and return to session
    printf("\033[2J\033[H");
  }
}

int start_client(int argc, char *argv[]) {
  struct sockaddr_un addr;
  int sock;
  message_t msg;
  fd_set read_fds;
  char input_buffer[BUFFER_SIZE];

  sock = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sock == -1) {
    perror("socket");
    return 1;
  }

  client_socket = sock; // Store for session switching

  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

  if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
    perror("connect");
    printf("Is the server running? Start with no arguments to run server.\n");
    return 1;
  }

  // Parse command line arguments
  if (argc >= 2) {
    if (strcmp(argv[1], "new") == 0) {
      msg.type = MSG_CREATE_SESSION;
      if (argc >= 3) {
        strncpy(msg.session_name, argv[2], sizeof(msg.session_name) - 1);
      } else {
        snprintf(msg.session_name, sizeof(msg.session_name), "session_%d",
                 getpid());
      }
    } else if (strcmp(argv[1], "attach") == 0) {
      msg.type = MSG_ATTACH_SESSION;
      if (argc >= 3) {
        msg.session_id = atoi(argv[2]);
      } else {
        msg.session_id = 0;
      }
    } else if (strcmp(argv[1], "list") == 0) {
      msg.type = MSG_LIST_SESSIONS;
      send(sock, &msg, sizeof(msg), 0);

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
    signal(SIGINT, cleanup_and_exit);
    signal(SIGTERM, cleanup_and_exit);
    signal(SIGHUP, cleanup_and_exit);
    signal(SIGWINCH, handle_winch);

    current_attached_session =
        (argv[1][0] == 'n') ? msg.session_id : (argc >= 3 ? atoi(argv[2]) : 0);

    save_cursor_position();
    enter_alternate_screen();

    int rows, cols;
    if (get_terminal_size(&rows, &cols) == 0) {
      message_t resize_msg = {0};
      resize_msg.type = MSG_RESIZE;
      resize_msg.rows = rows;
      resize_msg.cols = cols;
      send(sock, &resize_msg, sizeof(resize_msg), 0);
    }

    printf("Attached to session. Press Ctrl+B followed by number (1-4) to "
           "switch sessions, 's' for status, or Ctrl+D to detach.\n");
    fflush(stdout);

    if (setup_terminal() != 0) {
      return 1;
    }

    // Main client loop
    while (1) {
      FD_ZERO(&read_fds);
      FD_SET(STDIN_FILENO, &read_fds);
      FD_SET(sock, &read_fds);

      int max_fd = (sock > STDIN_FILENO) ? sock : STDIN_FILENO;

      if (select(max_fd + 1, &read_fds, NULL, NULL, NULL) == -1) {
        if (errno == EINTR)
          continue;
        break;
      }

      if (FD_ISSET(STDIN_FILENO, &read_fds)) {
        ssize_t bytes =
            read(STDIN_FILENO, input_buffer, sizeof(input_buffer) - 1);
        if (bytes > 0) {
          // Check for command mode (Ctrl+B)
          if (!command_mode && bytes == 1 && input_buffer[0] == 2) { // Ctrl+B
            command_mode = 1;
            continue; // Don't send Ctrl+B to the session
          }

          if (command_mode) {
            command_mode = 0; // Reset command mode

            if (bytes == 1) {
              switch (input_buffer[0]) {
              case '1':
                switch_to_session(0);
                continue;
              case '2':
                switch_to_session(1);
                continue;
              case '3':
                switch_to_session(2);
                continue;
              case '4':
                switch_to_session(3);
                continue;
              case 's':
              case 'S':
                show_session_status();
                continue;
              case 'd':
              case 'D':
                // Detach from session
                {
                  message_t detach_msg = {0};
                  detach_msg.type = MSG_DETACH_SESSION;
                  send(sock, &detach_msg, sizeof(detach_msg), 0);
                  printf("\nDetaching...\n");
                  fflush(stdout);
                  goto exit_loop;
                }
              default:
                // Invalid command, send both Ctrl+B and the character
                {
                  message_t input_msg = {0};
                  input_msg.type = MSG_DATA;
                  input_msg.data_len = 1;
                  input_msg.data[0] = 2; // Ctrl+B
                  send(sock, &input_msg, sizeof(input_msg), 0);

                  input_msg.data[0] = input_buffer[0];
                  send(sock, &input_msg, sizeof(input_msg), 0);
                }
                break;
              }
            } else {
              // Multiple characters after Ctrl+B, send Ctrl+B followed by the
              // characters
              message_t input_msg = {0};
              input_msg.type = MSG_DATA;
              input_msg.data_len = 1;
              input_msg.data[0] = 2; // Ctrl+B
              send(sock, &input_msg, sizeof(input_msg), 0);

              // Then send the actual input
              input_msg.data_len = bytes;
              memcpy(input_msg.data, input_buffer, bytes);
              send(sock, &input_msg, sizeof(input_msg), 0);
            }
            continue;
          }

          // Regular input handling
          if (bytes == 1 && input_buffer[0] == 4) { // Ctrl+D
            message_t detach_msg = {0};
            detach_msg.type = MSG_DETACH_SESSION;
            send(sock, &detach_msg, sizeof(detach_msg), 0);
            printf("\nDetaching...\n");
            fflush(stdout);
            break;
          }

          message_t input_msg = {0};
          input_msg.type = MSG_DATA;
          input_msg.data_len = bytes;
          memcpy(input_msg.data, input_buffer, bytes);

          if (send(sock, &input_msg, sizeof(input_msg), 0) == -1) {
            perror("send");
            break;
          }
        } else if (bytes == 0) {
          break;
        }
      }

      if (FD_ISSET(sock, &read_fds)) {
        message_t recv_msg;
        ssize_t bytes = recv(sock, &recv_msg, sizeof(recv_msg), 0);
        if (bytes == sizeof(recv_msg)) {
          if (recv_msg.type == MSG_DATA) {
            if (write(STDOUT_FILENO, recv_msg.data, recv_msg.data_len) == -1) {
              perror("write to stdout");
            }
          } else if (recv_msg.type == MSG_SCREEN_DUMP) {
            // This is screen content for newly attached client
            if (write(STDOUT_FILENO, recv_msg.data, recv_msg.data_len) == -1) {
              perror("write screen dump to stdout");
            }
          } else if (recv_msg.type == MSG_SUCCESS) {
            // Session switch confirmation or other success messages
            if (strstr(recv_msg.data, "Switched to session")) {
              // Extract session ID from the response and update current session
              int new_session_id = recv_msg.session_id;
              current_attached_session = new_session_id;
              // Briefly show success message
              printf("\033[32m[%s]\033[0m\r\n", recv_msg.data);
            }
            // The screen dump will follow automatically
          } else if (recv_msg.type == MSG_ERROR) {
            // Print error messages in red
            printf("\033[31m[Error: %s]\033[0m\r\n", recv_msg.data);
          }
        } else {
          printf("\nServer disconnected.\n");
          break;
        }
      }
    }

  exit_loop:
    restore_terminal();
    exit_alternate_screen();
    restore_cursor_position();
  }

  close(sock);
  return 0;
}

void cleanup_session(int session_id) {
  if (session_id < 0 || session_id >= session_count)
    return;

  sessions[session_id].active = 0;

  if (sessions[session_id].master_fd != -1) {
    close(sessions[session_id].master_fd);
    sessions[session_id].master_fd = -1;
  }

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
  if (session_id < 0 || session_id >= session_count ||
      !sessions[session_id].active) {
    return -1;
  }

  if (sessions[session_id].client_count >= MAX_CLIENTS_PER_SESSION) {
    return -1;
  }

  for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
    if (sessions[session_id].client_fds[i] == -1) {
      sessions[session_id].client_fds[i] = client_fd;
      sessions[session_id].client_count++;
      return 0;
    }
  }

  return -1;
}

void remove_client_from_session(int session_id, int client_fd) {
  if (session_id < 0 || session_id >= session_count)
    return;

  for (int i = 0; i < MAX_CLIENTS_PER_SESSION; i++) {
    if (sessions[session_id].client_fds[i] == client_fd) {
      sessions[session_id].client_fds[i] = -1;
      sessions[session_id].client_count--;

      for (int j = i; j < MAX_CLIENTS_PER_SESSION - 1; j++) {
        sessions[session_id].client_fds[j] =
            sessions[session_id].client_fds[j + 1];
        if (sessions[session_id].client_fds[j] == -1)
          break;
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
  return -1;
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

  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;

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
  printf("\033[?1049h");
  fflush(stdout);
  alternate_screen_active = 1;

  printf("\033[2J\033[H");
  printf("\033[?7h");
  fflush(stdout);
}

void exit_alternate_screen() {
  if (alternate_screen_active) {
    printf("\033[?1049l");
    fflush(stdout);
    alternate_screen_active = 0;
  }
}

void save_cursor_position() {
  printf("\033[s");
  fflush(stdout);
}

void restore_cursor_position() {
  printf("\033[u");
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
  (void)sig;

  if (current_attached_session == -1)
    return;

  int rows, cols;
  if (get_terminal_size(&rows, &cols) == 0) {
    struct sockaddr_un addr;
    int sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock == -1)
      return;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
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

void cleanup_and_exit() {
  restore_terminal();
  exit_alternate_screen();
  restore_cursor_position();
  exit(0);
}