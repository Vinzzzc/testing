#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sched.h>
#include <sys/mman.h>
#include <stdarg.h>
#include <errno.h>

#define MAX_MSG_SIZE 4096
#define LOG_BUFFER_LINES 100000
#define LOG_LINE_SIZE 128
#define TIMESTAMP_BUFFER_LINES 100000

char log_buffer[LOG_BUFFER_LINES][LOG_LINE_SIZE];
int log_index = 0;

char timestamp_log[TIMESTAMP_BUFFER_LINES][32];
int timestamp_index = 0;

void log_line(const char *fmt, ...) {
    if (log_index >= LOG_BUFFER_LINES) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(log_buffer[log_index], LOG_LINE_SIZE, fmt, args);
    va_end(args);
    log_index++;
}
void flush_log_buffer() {
    for (int i = 0; i < log_index; ++i) {
        printf("%s\n", log_buffer[i]);
    }
}

void log_timestamp(struct timespec* ts) {
    if (timestamp_index >= TIMESTAMP_BUFFER_LINES) return;
    snprintf(timestamp_log[timestamp_index], sizeof(timestamp_log[0]),
             "%ld.%09ld", ts->tv_sec, ts->tv_nsec);
    timestamp_index++;
}

void flush_timestamp_log(FILE* file) {
    for (int i = 0; i < timestamp_index; ++i) {
        fprintf(file, "%s\n", timestamp_log[i]);
    }
}

// Format current time as string
void current_time_str(char* buffer, size_t len) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    snprintf(buffer, len, "%ld.%09ld", ts.tv_sec, ts.tv_nsec);
}

// Parse start time in format HH:MM:SS.mmm
int parse_start_time(const char* str, struct timespec* target) {
    int hh, mm, ss, ms;
    if (sscanf(str, "%2d:%2d:%2d.%3d", &hh, &mm, &ss, &ms) != 4) {
        return -1;
    }
    struct timespec now_ts;
    clock_gettime(CLOCK_REALTIME, &now_ts);
    time_t now = now_ts.tv_sec;
    struct tm* now_tm = localtime(&now);

    now_tm->tm_hour = hh;
    now_tm->tm_min = mm;
    now_tm->tm_sec = ss;

    time_t target_sec = mktime(now_tm);
    if (target_sec == -1) return -1;

    target->tv_sec = target_sec;
    target->tv_nsec = ms * 1000000L;
    return 0;
}

// Sleep until target wall-clock time
void wait_until(const struct timespec* target) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);

    if ((target->tv_sec < now.tv_sec) ||
        (target->tv_sec == now.tv_sec && target->tv_nsec <= now.tv_nsec)) {
        return;  // already passed
    }

    int ret = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, target, NULL);
    if (ret != 0) {
        perror("clock_nanosleep failed");
    }
}

int main(int argc, char *argv[]) {
    if (argc != 7 && argc != 9) {
        fprintf(stderr, "Usage: %s <IP> <PORT> <BANDWIDTH_MBPS> <PACKET_SIZE> <SLEEP_MS> <RUN_TIME_SEC> [--start-time HH:MM:SS.mmm]\n", argv[0]);
        exit(EXIT_FAILURE);
    }

    const char* ip = argv[1];
    int port = atoi(argv[2]);
    double bandwidth_MBps = atof(argv[3]);
    int packet_size = atoi(argv[4]);
    int sleep_ms = atoi(argv[5]);
    int run_time_sec = atoi(argv[6]);

    if (packet_size <= 0 || packet_size > MAX_MSG_SIZE) {
        fprintf(stderr, "Error: Packet size must be between 1 and %d bytes\n", MAX_MSG_SIZE);
        exit(EXIT_FAILURE);
    }

    // Optional start time
    struct timespec start_wall_time;
    int has_start_time = 0;
    if (argc == 9) {
        if (strcmp(argv[7], "--start-time") != 0) {
            fprintf(stderr, "Invalid optional argument. Use --start-time HH:MM:SS.mmm\n");
            exit(EXIT_FAILURE);
        }
        if (parse_start_time(argv[8], &start_wall_time) != 0) {
            fprintf(stderr, "Invalid time format. Use HH:MM:SS.mmm\n");
            exit(EXIT_FAILURE);
        }
        has_start_time = 1;
    }

    // Optional: real-time enhancements
    mlockall(MCL_CURRENT | MCL_FUTURE);
    struct sched_param sp = { .sched_priority = 90 };
    sched_setscheduler(0, SCHED_FIFO, &sp);

    // Set up UDP socket
    int sockfd;
    struct sockaddr_in server_addr;
    char message[MAX_MSG_SIZE];
    char timestamp_str[64];

    if ((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
        perror("Socket creation failed");
        exit(EXIT_FAILURE);
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(port);
    inet_pton(AF_INET, ip, &server_addr.sin_addr);

    memset(message, 'A', packet_size);

    // Open log file for final timestamp flushing
    FILE* log_file = fopen("timestamps.log", "w");
    if (!log_file) {
        perror("Failed to open timestamps.log");
        close(sockfd);
        exit(EXIT_FAILURE);
    }

double bandwidth_bytes_per_sec = bandwidth_MBps * 1e6;
    double inter_packet_delay_sec = (double)packet_size / bandwidth_bytes_per_sec;

    // Calculate packets per burst if sleep_ms > 0
    int packets_per_burst = 1;
    if (sleep_ms > 0) {
        double bytes_per_burst = bandwidth_bytes_per_sec * (sleep_ms / 1000.0);
        packets_per_burst = (int)(bytes_per_burst / packet_size);
        if (packets_per_burst < 1) packets_per_burst = 1;
    }

    log_line("Configured for %.2f MB/s, packet size %d bytes.", bandwidth_MBps, packet_size);
    if (sleep_ms > 0) {
        log_line("Burst mode: %d packets per burst every %d ms.", packets_per_burst, sleep_ms);
    } else {
        log_line("Continuous mode: sending one packet every %.3f ms.", inter_packet_delay_sec * 1000);
    }
    log_line("Running for %d seconds.", run_time_sec);

    if (has_start_time) {
        log_line("Waiting until wall-clock time %s to start...", argv[8]);
        wait_until(&start_wall_time);
        log_line("Start time reached. Beginning transmission...");
    }

    struct timespec start_time, now;
    clock_gettime(CLOCK_REALTIME, &start_time);
    int packet_count = 0;

    if (sleep_ms > 0) {
        // Initialize next burst time to now
        struct timespec next_burst_time;
        clock_gettime(CLOCK_REALTIME, &next_burst_time);

        while (1) {
          clock_gettime(CLOCK_REALTIME, &now);

          double elapsed = (now.tv_sec - start_time.tv_sec) +
                     (now.tv_nsec - start_time.tv_nsec) / 1e9;

          if (elapsed >= run_time_sec)
            break;
            // Send a burst of packets
            for (int i = 0; i < packets_per_burst; ++i) {
                struct timespec ts_now;
                clock_gettime(CLOCK_REALTIME, &ts_now);
                log_timestamp(&ts_now);

                current_time_str(timestamp_str, sizeof(timestamp_str));
                ssize_t sent = sendto(sockfd, message, packet_size, 0, (struct sockaddr *)&server_addr, sizeof(server_addr));
                if (sent < 0) {
                    log_line("sendto failed at %s: %s", timestamp_str, strerror(errno));
                    break;
                }
                log_line("Sent packet %d (%d bytes) at %s", ++packet_count, packet_size, timestamp_str);
            }

            // Add sleep_ms milliseconds to next burst time
            next_burst_time.tv_nsec += sleep_ms * 1000000L;
            while (next_burst_time.tv_nsec >= 1000000000L) {
                next_burst_time.tv_nsec -= 1000000000L;
                next_burst_time.tv_sec += 1;
            }
            
// Sleep until the absolute next burst time
            int ret = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &next_burst_time, NULL);
            if (ret != 0 && ret != EINTR) {
                perror("clock_nanosleep failed");
            }
        }
    } else {
        // Continuous mode: send packets spaced by inter_packet_delay_sec
          while (1) {
          clock_gettime(CLOCK_REALTIME, &now);
          double elapsed = (now.tv_sec - start_time.tv_sec) +
                     (now.tv_nsec - start_time.tv_nsec) / 1e9;
          if (elapsed >= run_time_sec)
            break;
            struct timespec ts_now;
            clock_gettime(CLOCK_REALTIME, &ts_now);
            log_timestamp(&ts_now);

            current_time_str(timestamp_str, sizeof(timestamp_str));
            ssize_t sent = sendto(sockfd, message, packet_size, 0, (struct sockaddr *)&server_addr, sizeof(server_addr));
            if (sent < 0) {
                log_line("sendto failed at %s: %s", timestamp_str, strerror(errno));
                break;
            }
            log_line("Sent packet %d (%d bytes) at %s", ++packet_count, packet_size, timestamp_str);

            struct timespec sleep_time;
            sleep_time.tv_sec = 0;
            sleep_time.tv_nsec = (long)(inter_packet_delay_sec * 1e9);
            nanosleep(&sleep_time, NULL);
        }
    }

    log_line("Transmission complete. Total packets sent: %d", packet_count);

    // Flush logs
    flush_timestamp_log(log_file);
    fclose(log_file);
    close(sockfd);
    flush_log_buffer();

    return 0;
}