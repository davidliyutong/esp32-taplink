#include "port_forward.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "router.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *TAG = "port_forward";

enum
{
    PORT_FORWARD_TASK_STACK = 4096,
    PORT_FORWARD_TASK_PRIO = 4,
    PORT_FORWARD_SESSIONS_PER_RULE = 2,
    PORT_FORWARD_CONNECT_TIMEOUT_SEC = 10,
    PORT_FORWARD_IO_TIMEOUT_SEC = 30,
    PORT_FORWARD_IDLE_TIMEOUT_SEC = 1800,
    PORT_FORWARD_KEEPIDLE_SEC = 30,
    PORT_FORWARD_KEEPINTVL_SEC = 10,
    PORT_FORWARD_KEEPCNT = 3,
    PORT_FORWARD_ACCEPT_ERR_BACKOFF_MS = 200,
    PORT_FORWARD_ACCEPT_ERR_MAX_BACKOFF_MS = 5000,
    PORT_FORWARD_RELAY_BUF_SIZE = 1024,
};

typedef struct
{
    port_forward_rule_t rule;
    uint32_t listen_ip;
    uint32_t wifi_subnet;
    uint8_t wifi_prefix_len;
    SemaphoreHandle_t session_slots;
    uint8_t index;
} port_forward_listener_t;

typedef struct
{
    port_forward_listener_t *listener;
    int client_fd;
    uint8_t c2t_buf[PORT_FORWARD_RELAY_BUF_SIZE];
    size_t c2t_off;
    size_t c2t_len;
    uint8_t t2c_buf[PORT_FORWARD_RELAY_BUF_SIZE];
    size_t t2c_off;
    size_t t2c_len;
} port_forward_session_t;

static port_forward_listener_t s_listeners[TAPLINK_MAX_PORT_FORWARDS];
static TaskHandle_t s_listener_tasks[TAPLINK_MAX_PORT_FORWARDS];
static bool s_started;

static bool ip_in_subnet(uint32_t ip, uint32_t subnet, uint8_t prefix_len)
{
    uint32_t mask = router_prefix_to_netmask(prefix_len);
    return (ip & mask) == (subnet & mask);
}

static void format_ipv4(uint32_t addr, char *out, size_t out_len)
{
    uint8_t *ip = (uint8_t *)&addr;
    snprintf(out, out_len, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

static void configure_session_socket(int fd)
{
    struct timeval timeout = {
        .tv_sec = PORT_FORWARD_IO_TIMEOUT_SEC,
        .tv_usec = 0,
    };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    int keepalive = 1;
    int keepidle = PORT_FORWARD_KEEPIDLE_SEC;
    int keepintvl = PORT_FORWARD_KEEPINTVL_SEC;
    int keepcnt = PORT_FORWARD_KEEPCNT;
    int nodelay = 1;
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
}

static bool set_socket_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool restore_socket_flags(int fd, int flags)
{
    return fcntl(fd, F_SETFL, flags) == 0;
}

static bool connect_with_timeout(int fd, const struct sockaddr *addr, socklen_t addr_len, int timeout_sec)
{
    if (fd < 0 || fd >= FD_SETSIZE) {
        errno = EINVAL;
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return connect(fd, addr, addr_len) == 0;
    }

    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return connect(fd, addr, addr_len) == 0;
    }

    int rc = connect(fd, addr, addr_len);
    if (rc == 0) {
        restore_socket_flags(fd, flags);
        return true;
    }
    if (errno != EINPROGRESS) {
        restore_socket_flags(fd, flags);
        return false;
    }

    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(fd, &wfds);
    struct timeval timeout = {
        .tv_sec = timeout_sec,
        .tv_usec = 0,
    };

    rc = select(fd + 1, NULL, &wfds, NULL, &timeout);
    if (rc <= 0) {
        restore_socket_flags(fd, flags);
        if (rc == 0) {
            errno = ETIMEDOUT;
        }
        return false;
    }

    int so_error = 0;
    socklen_t so_error_len = sizeof(so_error);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &so_error_len) != 0) {
        restore_socket_flags(fd, flags);
        return false;
    }

    restore_socket_flags(fd, flags);
    if (so_error != 0) {
        errno = so_error;
        return false;
    }
    return true;
}

typedef enum
{
    RELAY_READ_OK = 0,
    RELAY_READ_EOF,
    RELAY_READ_ERR,
} relay_read_result_t;

typedef enum
{
    RELAY_WRITE_OK = 0,
    RELAY_WRITE_BROKEN,
    RELAY_WRITE_ERR,
} relay_write_result_t;

static relay_write_result_t flush_buffer_nonblock(int fd, uint8_t *buf, size_t *off, size_t *len)
{
    while (*off < *len) {
        int rc = send(fd, buf + *off, *len - *off, 0);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return RELAY_WRITE_OK;
            }
            if (errno == EPIPE) {
                *off = 0;
                *len = 0;
                return RELAY_WRITE_BROKEN;
            }
            return RELAY_WRITE_ERR;
        }
        if (rc == 0) {
            return RELAY_WRITE_ERR;
        }
        *off += (size_t)rc;
    }

    *off = 0;
    *len = 0;
    return RELAY_WRITE_OK;
}

static relay_read_result_t read_buffer_nonblock(int fd, uint8_t *buf, size_t buf_size, size_t *off, size_t *len)
{
    int rc = recv(fd, buf, buf_size, 0);
    if (rc < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
            return RELAY_READ_OK;
        }
        return RELAY_READ_ERR;
    }
    if (rc == 0) {
        return RELAY_READ_EOF;
    }
    *off = 0;
    *len = (size_t)rc;
    return RELAY_READ_OK;
}

static void session_task(void *arg)
{
    port_forward_session_t *session = (port_forward_session_t *)arg;
    port_forward_listener_t *listener = session->listener;
    int client_fd = session->client_fd;
    int target_fd = -1;

    struct sockaddr_in target = {
        .sin_family = AF_INET,
        .sin_port = htons(listener->rule.target_port),
        .sin_addr.s_addr = listener->rule.target_ip,
    };

    target_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (target_fd < 0) {
        ESP_LOGW(TAG, "rule %u: target socket failed: errno=%d", listener->index, errno);
        goto done;
    }
    configure_session_socket(target_fd);

    if (!connect_with_timeout(target_fd, (struct sockaddr *)&target, sizeof(target),
                              PORT_FORWARD_CONNECT_TIMEOUT_SEC)) {
        ESP_LOGW(TAG, "rule %u: connect target failed: errno=%d", listener->index, errno);
        goto done;
    }

    if (client_fd >= FD_SETSIZE || target_fd >= FD_SETSIZE || !set_socket_nonblock(client_fd) ||
        !set_socket_nonblock(target_fd)) {
        ESP_LOGW(TAG, "rule %u: failed to prepare non-blocking relay", listener->index);
        goto done;
    }

    ESP_LOGI(TAG, "rule %u: session connected", listener->index);

    bool client_eof = false;
    bool target_eof = false;
    bool target_shut_wr = false;
    bool client_shut_wr = false;

    while (true) {
        if (client_eof && session->c2t_len == 0 && !target_shut_wr) {
            shutdown(target_fd, SHUT_WR);
            target_shut_wr = true;
        }
        if (target_eof && session->t2c_len == 0 && !client_shut_wr) {
            shutdown(client_fd, SHUT_WR);
            client_shut_wr = true;
        }
        if (target_shut_wr && client_shut_wr) {
            break;
        }

        fd_set rfds;
        fd_set wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);

        if (!client_eof && session->c2t_len == 0) {
            FD_SET(client_fd, &rfds);
        } else if (session->c2t_len > 0) {
            FD_SET(target_fd, &wfds);
        }

        if (!target_eof && session->t2c_len == 0) {
            FD_SET(target_fd, &rfds);
        } else if (session->t2c_len > 0) {
            FD_SET(client_fd, &wfds);
        }

        int maxfd = client_fd > target_fd ? client_fd : target_fd;
        bool write_pending = (session->c2t_len > 0) || (session->t2c_len > 0);
        struct timeval timeout = {
            .tv_sec = write_pending ? PORT_FORWARD_IO_TIMEOUT_SEC : PORT_FORWARD_IDLE_TIMEOUT_SEC,
            .tv_usec = 0,
        };

        int rc = select(maxfd + 1, &rfds, &wfds, NULL, &timeout);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc <= 0) {
            break;
        }

        if (session->c2t_len > 0 && FD_ISSET(target_fd, &wfds)) {
            relay_write_result_t w =
                flush_buffer_nonblock(target_fd, session->c2t_buf, &session->c2t_off, &session->c2t_len);
            if (w == RELAY_WRITE_ERR) {
                break;
            }
            if (w == RELAY_WRITE_BROKEN) {
                client_eof = true;
                target_shut_wr = true;
            }
        }
        if (session->t2c_len > 0 && FD_ISSET(client_fd, &wfds)) {
            relay_write_result_t w =
                flush_buffer_nonblock(client_fd, session->t2c_buf, &session->t2c_off, &session->t2c_len);
            if (w == RELAY_WRITE_ERR) {
                break;
            }
            if (w == RELAY_WRITE_BROKEN) {
                target_eof = true;
                client_shut_wr = true;
            }
        }
        if (!client_eof && session->c2t_len == 0 && FD_ISSET(client_fd, &rfds)) {
            relay_read_result_t r = read_buffer_nonblock(client_fd, session->c2t_buf, sizeof(session->c2t_buf),
                                                         &session->c2t_off, &session->c2t_len);
            if (r == RELAY_READ_ERR) {
                break;
            }
            if (r == RELAY_READ_EOF) {
                client_eof = true;
            } else if (session->c2t_len > 0) {
                relay_write_result_t w =
                    flush_buffer_nonblock(target_fd, session->c2t_buf, &session->c2t_off, &session->c2t_len);
                if (w == RELAY_WRITE_ERR) {
                    break;
                }
                if (w == RELAY_WRITE_BROKEN) {
                    client_eof = true;
                    target_shut_wr = true;
                }
            }
        }
        if (!target_eof && session->t2c_len == 0 && FD_ISSET(target_fd, &rfds)) {
            relay_read_result_t r = read_buffer_nonblock(target_fd, session->t2c_buf, sizeof(session->t2c_buf),
                                                         &session->t2c_off, &session->t2c_len);
            if (r == RELAY_READ_ERR) {
                break;
            }
            if (r == RELAY_READ_EOF) {
                target_eof = true;
            } else if (session->t2c_len > 0) {
                relay_write_result_t w =
                    flush_buffer_nonblock(client_fd, session->t2c_buf, &session->t2c_off, &session->t2c_len);
                if (w == RELAY_WRITE_ERR) {
                    break;
                }
                if (w == RELAY_WRITE_BROKEN) {
                    target_eof = true;
                    client_shut_wr = true;
                }
            }
        }
    }

done:
    if (target_fd >= 0) {
        close(target_fd);
    }
    close(client_fd);
    xSemaphoreGive(listener->session_slots);
    free(session);
    vTaskDelete(NULL);
}

static void listener_task(void *arg)
{
    port_forward_listener_t *listener = (port_forward_listener_t *)arg;
    int listen_fd = -1;

    listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "rule %u: listen socket failed: errno=%d", listener->index, errno);
        vSemaphoreDelete(listener->session_slots);
        listener->session_slots = NULL;
        vTaskDelete(NULL);
        return;
    }

    int reuse = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(listener->rule.listen_port),
        .sin_addr.s_addr = listener->listen_ip,
    };

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        char bind_ip[16];
        format_ipv4(addr.sin_addr.s_addr, bind_ip, sizeof(bind_ip));
        ESP_LOGE(TAG, "rule %u: bind %s:%u failed: errno=%d", listener->index, bind_ip, listener->rule.listen_port,
                 errno);
        close(listen_fd);
        vSemaphoreDelete(listener->session_slots);
        listener->session_slots = NULL;
        vTaskDelete(NULL);
        return;
    }

    if (listen(listen_fd, PORT_FORWARD_SESSIONS_PER_RULE) != 0) {
        ESP_LOGE(TAG, "rule %u: listen failed: errno=%d", listener->index, errno);
        close(listen_fd);
        vSemaphoreDelete(listener->session_slots);
        listener->session_slots = NULL;
        vTaskDelete(NULL);
        return;
    }

    char listen_ip[16];
    char target_ip[16];
    format_ipv4(addr.sin_addr.s_addr, listen_ip, sizeof(listen_ip));
    format_ipv4(listener->rule.target_ip, target_ip, sizeof(target_ip));
    ESP_LOGI(TAG, "rule %u: %s:%u -> %s:%u", listener->index, listen_ip, listener->rule.listen_port, target_ip,
             listener->rule.target_port);

    uint32_t accept_err_count = 0;
    uint32_t accept_backoff_ms = PORT_FORWARD_ACCEPT_ERR_BACKOFF_MS;

    while (true) {
        struct sockaddr_in peer = {0};
        socklen_t peer_len = sizeof(peer);
        int client_fd = accept(listen_fd, (struct sockaddr *)&peer, &peer_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            accept_err_count++;
            if (accept_err_count == 1 || (accept_err_count % 10) == 0) {
                ESP_LOGW(TAG, "rule %u: accept failed (%lux): errno=%d", listener->index,
                         (unsigned long)accept_err_count, errno);
            }
            vTaskDelay(pdMS_TO_TICKS(accept_backoff_ms));
            if (accept_backoff_ms < PORT_FORWARD_ACCEPT_ERR_MAX_BACKOFF_MS) {
                accept_backoff_ms *= 2;
                if (accept_backoff_ms > PORT_FORWARD_ACCEPT_ERR_MAX_BACKOFF_MS) {
                    accept_backoff_ms = PORT_FORWARD_ACCEPT_ERR_MAX_BACKOFF_MS;
                }
            }
            continue;
        }
        accept_err_count = 0;
        accept_backoff_ms = PORT_FORWARD_ACCEPT_ERR_BACKOFF_MS;

        if (!ip_in_subnet(peer.sin_addr.s_addr, listener->wifi_subnet, listener->wifi_prefix_len)) {
            char peer_ip[16];
            format_ipv4(peer.sin_addr.s_addr, peer_ip, sizeof(peer_ip));
            ESP_LOGW(TAG, "rule %u: reject non-WiFi peer %s", listener->index, peer_ip);
            close(client_fd);
            continue;
        }

        if (xSemaphoreTake(listener->session_slots, 0) != pdTRUE) {
            ESP_LOGW(TAG, "rule %u: session limit reached", listener->index);
            close(client_fd);
            continue;
        }
        configure_session_socket(client_fd);

        port_forward_session_t *session = calloc(1, sizeof(*session));
        if (!session) {
            xSemaphoreGive(listener->session_slots);
            close(client_fd);
            continue;
        }
        session->listener = listener;
        session->client_fd = client_fd;

        char task_name[16];
        snprintf(task_name, sizeof(task_name), "pf_sess_%u", listener->index);
        if (xTaskCreate(session_task, task_name, PORT_FORWARD_TASK_STACK, session, PORT_FORWARD_TASK_PRIO, NULL) !=
            pdPASS) {
            ESP_LOGE(TAG, "rule %u: session task create failed", listener->index);
            free(session);
            xSemaphoreGive(listener->session_slots);
            close(client_fd);
        }
    }
}

static bool rule_is_valid(const taplink_config_t *cfg, const port_forward_rule_t *rule)
{
    if (!rule->enabled) {
        return false;
    }
    if (rule->listen_port == 0 || rule->listen_port == 80 || rule->target_port == 0) {
        return false;
    }
    if (rule->target_ip == 0 || !ip_in_subnet(rule->target_ip, cfg->usb_subnet, cfg->usb_prefix_len)) {
        return false;
    }
    return true;
}

esp_err_t port_forward_start(const taplink_config_t *cfg)
{
    if (s_started) {
        return ESP_OK;
    }

    esp_netif_ip_info_t wifi_ip;
    router_make_ip_info(cfg->wifi_subnet, cfg->wifi_prefix_len, true, &wifi_ip);

    for (int i = 0; i < TAPLINK_MAX_PORT_FORWARDS; i++) {
        const port_forward_rule_t *rule = &cfg->port_forwards[i];
        if (!rule_is_valid(cfg, rule)) {
            continue;
        }

        bool duplicate = false;
        for (int j = 0; j < i; j++) {
            if (cfg->port_forwards[j].enabled && cfg->port_forwards[j].listen_port == rule->listen_port) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            ESP_LOGW(TAG, "rule %d skipped: duplicate listen port %u", i, rule->listen_port);
            continue;
        }

        s_listeners[i] = (port_forward_listener_t){
            .rule = *rule,
            .listen_ip = wifi_ip.ip.addr,
            .wifi_subnet = cfg->wifi_subnet,
            .wifi_prefix_len = cfg->wifi_prefix_len,
            .index = i,
        };
        s_listeners[i].session_slots =
            xSemaphoreCreateCounting(PORT_FORWARD_SESSIONS_PER_RULE, PORT_FORWARD_SESSIONS_PER_RULE);
        if (!s_listeners[i].session_slots) {
            ESP_LOGE(TAG, "rule %d skipped: semaphore allocation failed", i);
            continue;
        }

        char task_name[16];
        snprintf(task_name, sizeof(task_name), "pf_listen_%d", i);
        if (xTaskCreate(listener_task, task_name, PORT_FORWARD_TASK_STACK, &s_listeners[i], PORT_FORWARD_TASK_PRIO,
                        &s_listener_tasks[i]) != pdPASS) {
            ESP_LOGE(TAG, "rule %d skipped: listener task create failed", i);
            vSemaphoreDelete(s_listeners[i].session_slots);
            s_listeners[i].session_slots = NULL;
        }
    }

    s_started = true;
    return ESP_OK;
}
