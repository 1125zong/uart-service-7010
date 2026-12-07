/*
 * =====================================================================================
 *
 * Filename:  ConfigTaskManager.c
 *
 * Description:  实现 ConfigTaskManager 任务，包含完整的协议处理逻辑。
 *
 * =====================================================================================
 */
#include "app_net_cfg.h"
#include "app_uart.h"
#include "app_net_proto.h"
#include "app_net.h"
#include "app_net_con.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_arp.h>

#include <linux/netlink.h>
#include <linux/rtnetlink.h>

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>

// 内部宏定义
#define INACTIVITY_TIMEOUT_SECONDS 300 // 5分钟无活动则超时

/* ------------------ Private Function Prototypes ------------------ */
static void cleanup_config_connection(int index);
static int handle_config_client(int index);
static int handle_serial_port_command(ClientSession *session);
static void process_command_frame(int session_index, const unsigned char *frame, int len);

/* ------------------ Module-level static variables ------------------ */
ClientSession s_sessions[MAX_CONFIG_CLIENTS];
static int s_num_active_sessions = 0;

/* ------------------ Global Variable Definitions ------------------ */

/**
 * @brief ConfigTaskManager 的主入口函数，用来处理驱动发来的CMD命令
 */
void *ConfigTaskManager(void *arg)
{
    int i;
    int id = *(int *)arg;
    LOG_INFO("ConfigTaskManager: Starting, id=%d\n", id);
    LOG_INFO("ConfigTaskManager: Starting\n");

    int ret = pthread_setname_np(pthread_self(), "tConfigManager");
    if (ret != 0)
    {
        LOG_ERROR("ConfigTaskManager: Failed to set thread name: %s", strerror(errno));
        return NULL;
    }

    // 初始化会话列表
    for (i = 0; i < MAX_CONFIG_CLIENTS; i++)
    {
        s_sessions[i].fd = -1;
        s_sessions[i].rx_bytes = 0;
    }

    while (1)
    {
        /* ------------------ 1. 检查并接管新连接 ------------------ */
        NewConnectionMsg msg;

        // cmd
        while (msgQReceive(g_config_conn_q, (char *)&msg, sizeof(msg), NO_WAIT) == sizeof(NewConnectionMsg))
        {
            if (dev_is_rebooting())
            {
                shutdown(msg.client_fd, SHUT_RDWR);
                close(msg.client_fd);
                continue;
            }

            /* 先检查全局会话表容量，未接纳的连接不增加任何计数 */
            if (s_num_active_sessions >= MAX_CONFIG_CLIENTS)
            {
                LOG_WARN("Config session table full, rejecting fd=%d\n", msg.client_fd);
                close(msg.client_fd);
                continue;
            }

            /* 串口命令连接与数据连接分别限制 */
            if (msg.type == CONN_TYPE_REALCOM_CMD)
            {
                if (msg.channel_index < 0 || msg.channel_index >= NUM_PORTS)
                {
                    close(msg.client_fd);
                    continue;
                }

                if (semTake(g_config_mutex, WAIT_FOREVER) != OK)
                {
                    close(msg.client_fd);
                    continue;
                }

                if (dev_is_rebooting())
                {
                    semGive(g_config_mutex);
                    shutdown(msg.client_fd, SHUT_RDWR);
                    close(msg.client_fd);
                    continue;
                }

                ChannelState *channel = &g_system_config.channels[msg.channel_index];

                int connection_limit = channel->max_connections;
                int client_count = channel->cmd_net_info.num_clients;

                if (connection_limit < 1 || connection_limit > MAX_CLIENTS_PER_CHANNEL || client_count < 0 ||
                    client_count >= connection_limit || client_count >= MAX_CLIENTS_PER_CHANNEL)
                {
                    semGive(g_config_mutex);

                    LOG_WARN("Ch %d CMD connection rejected: count=%d, limit=%d\n", msg.channel_index, client_count,
                             connection_limit);

                    close(msg.client_fd);
                    continue;
                }

                channel->cmd_net_info.client_fds[client_count] = msg.client_fd;
                channel->cmd_net_info.num_clients = client_count + 1;
                channel->cmd_net_info.state = NET_STATE_CONNECTED;

                semGive(g_config_mutex);
            }

            /* 所有检查通过后，才正式加入会话表 */
            int new_index = s_num_active_sessions;

            s_sessions[new_index].fd = msg.client_fd;
            s_sessions[new_index].type = msg.type;
            s_sessions[new_index].channel_index = msg.channel_index;
            s_sessions[new_index].last_activity_time = time(NULL);
            s_sessions[new_index].rx_bytes = 0;
            s_sessions[new_index].uart_command_deferred = 0;

            s_num_active_sessions++;

            LOG_INFO("Accepted config connection fd=%d, type=%d, channel=%d\n", msg.client_fd, msg.type,
                     msg.channel_index);
        }

        if (s_num_active_sessions == 0)
        {
            // taskDelay(sysClkRateGet()); // 没有连接时，休眠1秒
            taskDelay(1); // 没有连接时，休眠1秒
            continue;
        }

        /* ------------------ 2. 构建select监听集合 ------------------ */
        fd_set read_fds;
        int max_fd = 0;
        int has_deferred_command = 0;
        FD_ZERO(&read_fds);

        for (i = 0; i < s_num_active_sessions; i++)
        {
            if (s_sessions[i].uart_command_deferred)
            {
                has_deferred_command = 1;
                if (s_sessions[i].rx_bytes == MAX_COMMAND_LEN)
                {
                    continue; /* 留出空间后再读取这个连接 */
                }
            }
            FD_SET(s_sessions[i].fd, &read_fds);
            if (s_sessions[i].fd > max_fd)
            {
                max_fd = s_sessions[i].fd;
            }
        }

        /* ------------------ 3. 阻塞等待事件 ------------------ */
        struct timeval timeout = {5, 0};
        if (has_deferred_command)
        {
            timeout.tv_sec = 0;
            timeout.tv_usec = 10000;
        }
        int ret = select(max_fd + 1, &read_fds, NULL, NULL, &timeout);

        if (ret < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            LOG_ERROR("ConfigTaskManager: select() error");
            taskDelay(1);
            continue;
        }

        /* ------------------ 4. 处理就绪的连接和超时 ------------------ */
        time_t now = time(NULL);
        // 从后往前遍历，方便在循环中安全地移除断开的连接
        for (i = s_num_active_sessions - 1; i >= 0; i--)
        {
            int connection_alive = 1; // 1 for true
            if (FD_ISSET(s_sessions[i].fd, &read_fds))
            {
                // 有数据可读
                s_sessions[i].last_activity_time = now;
                connection_alive = handle_config_client(i);
            }
            else if (s_sessions[i].uart_command_deferred)
            {
                connection_alive = handle_serial_port_command(&s_sessions[i]);
            }
            else if (ret == 0 && s_sessions[i].type != CONN_TYPE_REALCOM_CMD)
            {
                // select超时，检查此连接是否不活动超时
                if ((now - s_sessions[i].last_activity_time) > INACTIVITY_TIMEOUT_SECONDS)
                {
                    LOG_INFO("ConfigTaskManager: fd=%d timed out due to inactivity.\n", s_sessions[i].fd);
                    connection_alive = 0; // 0 for false
                }
            }

            if (connection_alive == 0)
            {
                cleanup_config_connection(i);
            }
        }
    }

    return NULL;
}

static void set_uart_command_deferred(ClientSession *session, int deferred)
{
    if (session->uart_command_deferred == deferred)
    {
        return;
    }

    semTake(g_config_mutex, WAIT_FOREVER);
    ChannelState *channel = &g_system_config.channels[session->channel_index];
    if (deferred)
    {
        channel->uart_reconfigure_waiters++;
    }
    else if (channel->uart_reconfigure_waiters > 0)
    {
        channel->uart_reconfigure_waiters--;
    }

    session->uart_command_deferred = deferred;
    semGive(g_config_mutex);
}

static int handle_serial_port_command(ClientSession *session)
{
    ChannelState *channel = &g_system_config.channels[session->channel_index];
    int consumed = 0;
    int deferred = 0;

    /* ASPP 帧由命令字、负载长度和负载组成，TCP 可以任意拆分。 */
    while (session->rx_bytes - consumed >= ASPP_HEADER_LEN)
    {
        unsigned char *frame = &session->rx_buffer[consumed];
        int frame_len = ASPP_HEADER_LEN + frame[1];
        if (session->rx_bytes - consumed < frame_len)
        {
            break;
        }

        int result = handle_command(channel, session->fd, (char *)frame, frame_len, session->channel_index);
        if (result == ERROR)
        {
            return 0;
        }
        if (result == ASPP_COMMAND_DEFERRED)
        {
            deferred = 1;
            break;
        }
        consumed += frame_len;
    }

    if (consumed > 0)
    {
        session->rx_bytes -= consumed;
        memmove(session->rx_buffer, session->rx_buffer + consumed, session->rx_bytes);
    }
    set_uart_command_deferred(session, deferred);
    return 1;
}

/**
 * @brief 处理全局设备配置指令 (CONN_TYPE_SETTING)
 * @details 从字节流中解析出带 A5A5 帧头帧尾的完整协议帧，并交给 process_command_frame 处理。
 */
static void handle_global_setting_frame(int session_index, ClientSession *session)
{
    while (session->rx_bytes >= MIN_FRAME_SIZE)
    {
        int frame_start = -1, frame_end = -1, i;

        // 1. 寻找帧头 (0xA5A5)
        for (i = 0; i <= session->rx_bytes - 2; i++)
        {
            if (session->rx_buffer[i] == HEAD_ID_B1 && session->rx_buffer[i + 1] == HEAD_ID_B2)
            {
                frame_start = i;
                break;
            }
        }

        if (frame_start == -1)
        {
            // 缓冲区中没有帧头，所有数据都可能是无效的，但为了安全，只丢弃部分
            // 这样可以防止因丢失一个字节而丢弃整个缓冲区
            session->rx_bytes = 0;
            break;
        }

        // 如果帧头不在缓冲区开头，丢弃之前的所有垃圾数据
        if (frame_start > 0)
        {
            memmove(session->rx_buffer, session->rx_buffer + frame_start, session->rx_bytes - frame_start);
            session->rx_bytes -= frame_start;
        }

        // 2. 在找到帧头后，寻找帧尾 (0x5A5A)
        // 帧尾至少在帧头后4个字节 (Cmd+Sub+End)
        if (session->rx_bytes >= MIN_FRAME_SIZE)
        {
            for (i = MIN_FRAME_SIZE - 2; i <= session->rx_bytes - 2; i++)
            {
                if (session->rx_buffer[i] == END_ID_B1 && session->rx_buffer[i + 1] == END_ID_B2)
                {
                    frame_end = i;
                    break;
                }
            }
        }

        if (frame_end != -1)
        {
            // 找到了一个完整的帧
            int frame_len = frame_end + 2;
            process_command_frame(session_index, session->rx_buffer, frame_len);
            // 从缓冲区中移除已处理的帧
            memmove(session->rx_buffer, session->rx_buffer + frame_len, session->rx_bytes - frame_len);
            session->rx_bytes -= frame_len;
        }
        else
        {
            break;
        }
    }
}

/**
 * @brief 接收数据并根据连接类型分发到不同的处理函数
 * @return 1 表示连接存活, 0 表示连接断开
 */
static int handle_config_client(int index)
{
    ClientSession *session = &s_sessions[index];

    int n = recv(session->fd, (char *)session->rx_buffer + session->rx_bytes, MAX_COMMAND_LEN - session->rx_bytes, 0);

    // 打印接收到的数据
    // LOG_DEBUG("Received %d bytes on fd %d: %s\n", n, session->fd, session->rx_buffer);

    if (n > 0)
    {
        session->rx_bytes += n;
        if (session->type == CONN_TYPE_REALCOM_CMD)
        {
            return handle_serial_port_command(session);
        }

        else if (session->type == CONN_TYPE_SETTING)
        {
            LOG_DEBUG("CONN_TYPE_SETTING");
            handle_global_setting_frame(index, session);
        }
        return 1;
    }
    else if (n == 0)
    {
        // 链接断开，关闭socket，修改连接状态
        LOG_DEBUG("ConfigTask: Client disconnected on fd %d\n", session->fd);
        //        shutdown(session->fd, SHUT_RDWR);
        //        close(session->fd);
        //        session->fd = -1;

        return 0;
    }
    else
    {
        return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINTR;
    }

    return 1;
}

/**
 * @brief 用于全局配置指令
 */
static void process_command_frame(int session_index, const unsigned char *frame, int len)
{
    unsigned char cmd_id = frame[2];
    switch (cmd_id)
    {
    case CMD_OVERVIEW:
        // handle_overview_request(session_index);
        break;
    case CMD_BASIC_SETTINGS:
        handle_basic_settings_request(session_index, frame, len);
        break;
    case CMD_NETWORK_SETTINGS:
        // handle_network_settings_request(session_index, frame, len);
        break;
    case CMD_SERIAL_SETTINGS:
        handle_serial_settings_request(session_index, frame, len);
        break;
    case CMD_OPERATING_SETTINGS:
        handle_operating_settings_request(session_index, frame, len);
        break;
    case CMD_MONITOR:
        handle_monitor_request(session_index, frame, len);
        break;
    case CMD_ADMIN:
        handle_change_password_request(session_index, frame, len);
        break;
    default:
        LOG_WARN("Unknown command ID: 0x%02X", cmd_id);
        break;
    }
}

/**
 * @brief 清理一个已断开的配置连接 (全局或单个串口)
 * @details 关闭socket，从会话列表中移除，并根据情况更新通道状态。
 * 特别是，当一个通道的所有网络连接（数据和命令）都断开时，
 * 它会将该通道的物理串口状态（uart_state）更新为 CLOSED。
 * * @param index 要清理的会话在 s_sessions 数组中的索引
 */
static void cleanup_config_connection(int index)
{
    int i = 0;
    if (index < 0 || index >= s_num_active_sessions)
    {
        LOG_WARN("cleanup_config_connection: Invalid index %d.", index);
        return;
    }

    ClientSession *session = &s_sessions[index];
    int fd_to_close = session->fd;

    // --- 步骤 1: 如果是特定通道的命令连接，则更新其状态 ---
    if (session->type == CONN_TYPE_REALCOM_CMD && session->channel_index >= 0)
    {
        int channel_index = session->channel_index;
        set_uart_command_deferred(session, 0);

        semTake(g_config_mutex, WAIT_FOREVER);
        ChannelState *channel = &g_system_config.channels[channel_index];

        // 在该通道的客户端数组中查找并移除 fd
        int client_found = 0;
        for (i = 0; i < channel->cmd_net_info.num_clients; i++)
        {
            if (channel->cmd_net_info.client_fds[i] == fd_to_close)
            {
                // 找到了，用最后一个元素覆盖当前位置，然后缩减数组大小
                int last_client_index = channel->cmd_net_info.num_clients - 1;
                channel->cmd_net_info.client_fds[i] = channel->cmd_net_info.client_fds[last_client_index];
                channel->cmd_net_info.client_fds[last_client_index] = -1; // 清理
                channel->cmd_net_info.num_clients--;
                client_found = 1;
                break;
            }
        }

        // 如果这是最后一个命令客户端，更新网络状态
        if (client_found && channel->cmd_net_info.num_clients == 0)
        {
            channel->cmd_net_info.state = NET_STATE_LISTENING;
            LOG_INFO("ConfigTask: Ch %d has no CMD clients left. State -> LISTENING.\n", channel_index);

            // *** 检查数据通道是否也已没有客户端 ***
            if (channel->data_net_info.num_clients == 0)
            {
                channel->uart_close_pending = (channel->uart_state == UART_STATE_OPENED);
            }
        }
        semGive(g_config_mutex);
    }

    // --- 步骤 2: 关闭 socket 文件描述符 ---
    close(fd_to_close);
    LOG_INFO("ConfigTask: Cleaned up client fd=%d.\n", fd_to_close);

    // --- 步骤 3: 从全局会话数组 s_sessions 中移除 ---
    // 通过将最后一个元素移动到当前位置来高效地删除，避免移动整个数组
    int last_index = s_num_active_sessions - 1;
    if (index != last_index)
    {
        s_sessions[index] = s_sessions[last_index];
    }
    // 清理最后一个元素的数据
    s_sessions[last_index].fd = -1;
    s_sessions[last_index].type = 0;
    s_sessions[last_index].channel_index = -1;
    s_num_active_sessions--;
}

/* 接口名只在此处维护；LAN2 沿用旧 MAC 设置的 eth2，启用前应核实硬件。 */
static const char *const s_lan_interfaces[NET_NUM] = {"eth0", "eth2"};

const char *net_cfg_interface_name(int index)
{
    if (index < 0 || index >= NET_NUM)
    {
        return NULL;
    }
    return s_lan_interfaces[index];
}

int net_cfg_parse_ipv4(const char *text, uint32_t *address)
{
    unsigned char bytes[4];
    const char *p = text;

    if (text == NULL || address == NULL)
    {
        return ERROR;
    }
    for (int i = 0; i < 4; ++i)
    {
        unsigned int value = 0;
        int digits = 0;

        while (*p >= '0' && *p <= '9')
        {
            value = value * 10 + (unsigned int)(*p++ - '0');
            if (++digits > 3 || value > 255)
            {
                return ERROR;
            }
        }
        if (digits == 0 || (i < 3 ? *p != '.' : *p != '\0'))
        {
            return ERROR;
        }
        bytes[i] = (unsigned char)value;
        if (i < 3)
        {
            ++p;
        }
    }
    memcpy(address, bytes, sizeof(bytes));
    return OK;
}

// 判断一个 IPv4 地址是否属于可用的单播地址
static int net_cfg_is_unicast(uint32_t host_ip)
{
    unsigned int first = host_ip >> 24;
    return first != 0 && first != 127 && first < 224;
}

int net_cfg_validate_static_settings(uint32_t ip, uint32_t mask, uint32_t gateway)
{
    uint32_t host_ip = ntohl(ip);
    uint32_t host_mask = ntohl(mask);
    uint32_t host_gateway = ntohl(gateway);
    uint32_t host_bits = ~host_mask;

    if (host_mask == 0 || host_bits < 3 || (host_bits & (host_bits + 1U)) != 0)
    {
        return ERROR;
    }
    if (!net_cfg_is_unicast(host_ip) || (host_ip & host_bits) == 0 || (host_ip & host_bits) == host_bits)
    {
        return ERROR;
    }
    if (host_gateway != 0 && (!net_cfg_is_unicast(host_gateway) || host_gateway == host_ip ||
                              (host_gateway & host_mask) != (host_ip & host_mask) || (host_gateway & host_bits) == 0 ||
                              (host_gateway & host_bits) == host_bits))
    {
        return ERROR;
    }
    return OK;
}

static int net_cfg_init_ifreq(struct ifreq *request, const char *interface_name)
{
    if (interface_name == NULL || interface_name[0] == '\0' || strlen(interface_name) >= IFNAMSIZ)
    {
        errno = EINVAL;
        return ERROR;
    }

    memset(request, 0, sizeof(*request));
    memcpy(request->ifr_name, interface_name, strlen(interface_name) + 1);

    return OK;
}

static int net_cfg_change_up_flag(int fd, const char *interface_name, int up)
{
    struct ifreq request;

    if (net_cfg_init_ifreq(&request, interface_name) != OK || ioctl(fd, SIOCGIFFLAGS, &request) < 0)
    {
        return ERROR;
    }

    if (up)
    {
        request.ifr_flags |= IFF_UP;
    }
    else
    {
        request.ifr_flags &= ~IFF_UP;
    }

    return ioctl(fd, SIOCSIFFLAGS, &request);
}

/* ip 和 mask 都是网络字节序。mask 为 NULL 时只设置 IP。成功后启用网卡。 */
int net_cfg_set_ipv4(const char *interface_name, uint32_t ip, const uint32_t *mask)
{
    struct ifreq request;
    struct sockaddr_in address = {0};
    int result = ERROR;
    int saved_errno;
    int fd;

    if (net_cfg_init_ifreq(&request, interface_name) != OK)
    {
        return ERROR;
    }

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return ERROR;
    }

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = ip;
    memcpy(&request.ifr_addr, &address, sizeof(address));

    if (ioctl(fd, SIOCSIFADDR, &request) < 0)
    {
        goto done;
    }

    if (mask != NULL)
    {
        address.sin_addr.s_addr = *mask;
        memcpy(&request.ifr_netmask, &address, sizeof(address));

        if (ioctl(fd, SIOCSIFNETMASK, &request) < 0)
        {
            goto done;
        }
    }

    result = net_cfg_change_up_flag(fd, interface_name, 1);

done:
    saved_errno = errno;
    close(fd);
    errno = saved_errno;

    return result;
}

/* 查询同一条 IPv4 地址记录的 IP 和掩码。 */
int net_cfg_get_ipv4(const char *interface_name, uint32_t *ip, uint32_t *mask)
{
    struct ifaddrs *addresses;
    int result = ERROR;
    int saved_errno = EADDRNOTAVAIL;

    if (interface_name == NULL || (ip == NULL && mask == NULL))
    {
        errno = EINVAL;
        return ERROR;
    }

    if (getifaddrs(&addresses) < 0)
    {
        return ERROR;
    }

    for (struct ifaddrs *entry = addresses; entry != NULL; entry = entry->ifa_next)
    {
        if (entry->ifa_addr == NULL || entry->ifa_addr->sa_family != AF_INET ||
            strcmp(entry->ifa_name, interface_name) != 0)
        {
            continue;
        }

        if (mask != NULL && (entry->ifa_netmask == NULL || entry->ifa_netmask->sa_family != AF_INET))
        {
            continue;
        }

        if (ip != NULL)
        {
            *ip = ((struct sockaddr_in *)entry->ifa_addr)->sin_addr.s_addr;
        }

        if (mask != NULL)
        {
            *mask = ((struct sockaddr_in *)entry->ifa_netmask)->sin_addr.s_addr;
        }

        result = OK;
        break;
    }

    freeifaddrs(addresses);

    if (result != OK)
    {
        errno = saved_errno;
    }

    return result;
}

int net_cfg_set_mac_address(int index, const unsigned char mac[6])
{
    const char *interface_name = net_cfg_interface_name(index);
    struct ifreq request;
    int result;
    int up_result;
    int saved_errno;
    int fd;

    if (index < 0 || index >= APP_LAN_COUNT || mac == NULL || net_cfg_init_ifreq(&request, interface_name) != OK)
    {
        errno = EINVAL;
        return ERROR;
    }

    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        return ERROR;
    }

    if (net_cfg_change_up_flag(fd, interface_name, 0) != OK)
    {
        saved_errno = errno;
        close(fd);
        errno = saved_errno;

        return ERROR;
    }

    request.ifr_hwaddr.sa_family = ARPHRD_ETHER;
    memcpy(request.ifr_hwaddr.sa_data, mac, 6);

    result = ioctl(fd, SIOCSIFHWADDR, &request);
    saved_errno = errno;

    /* 与原实现一致：修改 MAC 失败时，也尝试重新启用网卡。 */
    up_result = net_cfg_change_up_flag(fd, interface_name, 1);

    if (result == OK)
    {
        saved_errno = errno;
    }

    close(fd);
    errno = saved_errno;

    return result == OK && up_result == OK ? OK : ERROR;
}

/* 保留查询得到的完整路由属性，删除时精确指定原来的路由。 */
typedef struct
{
    struct nlmsghdr header;
    struct rtmsg route;
    unsigned char attributes[1024];
} NetCfgRouteMessage;

typedef struct
{
    NetCfgRouteMessage message;
    uint32_t metric;
    uint32_t gateway;
    int found;
} NetCfgDefaultRoute;

/* 只选择 main 表中、指定接口的普通 IPv4 默认路由。 */
static int net_cfg_select_default_route(struct nlmsghdr *header, unsigned int interface_index, NetCfgDefaultRoute *selected)
{
    struct rtmsg *route;
    uint32_t table;
    uint32_t output_index = 0;
    uint32_t metric = 0;
    uint32_t gateway = 0;
    int attribute_bytes;

    if (header->nlmsg_len < NLMSG_LENGTH(sizeof(struct rtmsg)))
    {
        errno = EPROTO;
        return ERROR;
    }

    route = NLMSG_DATA(header);

    if (route->rtm_family != AF_INET || route->rtm_dst_len != 0 || route->rtm_src_len != 0 || route->rtm_tos != 0 ||
        route->rtm_type != RTN_UNICAST)
    {
        return OK;
    }

    table = route->rtm_table;
    attribute_bytes = RTM_PAYLOAD(header);

    for (struct rtattr *attribute = RTM_RTA(route); RTA_OK(attribute, attribute_bytes);
         attribute = RTA_NEXT(attribute, attribute_bytes))
    {
        switch (attribute->rta_type)
        {
        case RTA_TABLE:
        case RTA_OIF:
        case RTA_PRIORITY:
        case RTA_GATEWAY:
            if (RTA_PAYLOAD(attribute) < sizeof(uint32_t))
            {
                errno = EPROTO;
                return ERROR;
            }

            if (attribute->rta_type == RTA_TABLE)
            {
                memcpy(&table, RTA_DATA(attribute), sizeof(table));
            }
            else if (attribute->rta_type == RTA_OIF)
            {
                memcpy(&output_index, RTA_DATA(attribute), sizeof(output_index));
            }
            else if (attribute->rta_type == RTA_PRIORITY)
            {
                memcpy(&metric, RTA_DATA(attribute), sizeof(metric));
            }
            else
            {
                memcpy(&gateway, RTA_DATA(attribute), sizeof(gateway));
            }
            break;

        default:
            break;
        }
    }

    if (attribute_bytes != 0)
    {
        errno = EPROTO;
        return ERROR;
    }

    /* 同一网口有多条默认路由时，选择 metric 最小的一条。 */
    if (table != RT_TABLE_MAIN || output_index != interface_index || (selected->found && metric >= selected->metric))
    {
        return OK;
    }

    if (header->nlmsg_len > sizeof(selected->message))
    {
        errno = EOVERFLOW;
        return ERROR;
    }

    memcpy(&selected->message, header, header->nlmsg_len);
    selected->metric = metric;
    selected->gateway = gateway;
    selected->found = 1;

    return OK;
}

/*
 * 每次调用使用独立 socket。
 * selected 非 NULL：接收完整路由查询结果。
 * selected 为 NULL：等待修改操作的内核 ACK。
 */
static int net_cfg_route_request(NetCfgRouteMessage *request, unsigned int interface_index,
                                 NetCfgDefaultRoute *selected)
{
    struct sockaddr_nl local = {0};
    struct sockaddr_nl kernel = {0};
    struct timeval timeout = {3, 0};
    unsigned char *buffer = NULL;
    const size_t capacity = 32768;
    int result = ERROR;
    int saved_errno;
    int fd;
    ssize_t count;

    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
    {
        return ERROR;
    }

    local.nl_family = AF_NETLINK;
    kernel.nl_family = AF_NETLINK;

    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        goto done;
    }

    buffer = malloc(capacity);
    if (buffer == NULL)
    {
        errno = ENOMEM;
        goto done;
    }

    request->header.nlmsg_seq = 1;
    request->header.nlmsg_pid = 0;

    do
    {
        count = sendto(fd, request, request->header.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel));
    } while (count < 0 && errno == EINTR);

    if (count < 0)
    {
        goto done;
    }

    if ((size_t)count != request->header.nlmsg_len)
    {
        errno = EIO;
        goto done;
    }

    for (;;)
    {
        struct sockaddr_nl sender = {0};
        struct iovec vector = {buffer, capacity};
        struct msghdr message = {0};
        int remaining;

        message.msg_name = &sender;
        message.msg_namelen = sizeof(sender);
        message.msg_iov = &vector;
        message.msg_iovlen = 1;

        do
        {
            count = recvmsg(fd, &message, 0);
        } while (count < 0 && errno == EINTR);

        if (count < 0)
        {
            goto done;
        }

        if (count == 0 || (message.msg_flags & MSG_TRUNC))
        {
            errno = count == 0 ? EIO : EOVERFLOW;
            goto done;
        }

        if (sender.nl_pid != 0)
        {
            continue;
        }

        remaining = (int)count;

        for (struct nlmsghdr *header = (struct nlmsghdr *)buffer; NLMSG_OK(header, remaining);
             header = NLMSG_NEXT(header, remaining))
        {
            if (header->nlmsg_seq != 1)
            {
                continue;
            }

            if (header->nlmsg_flags & NLM_F_DUMP_INTR)
            {
                errno = EAGAIN;
                goto done;
            }

            if (header->nlmsg_type == NLMSG_ERROR)
            {
                struct nlmsgerr *error;

                if (header->nlmsg_len < NLMSG_LENGTH(sizeof(struct nlmsgerr)))
                {
                    errno = EPROTO;
                    goto done;
                }

                error = NLMSG_DATA(header);

                if (error->error != 0)
                {
                    errno = -error->error;
                    goto done;
                }

                if (selected == NULL)
                {
                    result = OK;
                    goto done;
                }
            }
            else if (header->nlmsg_type == NLMSG_DONE && selected != NULL)
            {
                int dump_error = 0;

                if (NLMSG_PAYLOAD(header, 0) >= sizeof(dump_error))
                {
                    memcpy(&dump_error, NLMSG_DATA(header), sizeof(dump_error));
                }

                if (dump_error != 0)
                {
                    errno = dump_error < 0 ? -dump_error : dump_error;
                    goto done;
                }

                result = OK;
                goto done;
            }
            else if (header->nlmsg_type == NLMSG_OVERRUN)
            {
                errno = ENOBUFS;
                goto done;
            }
            else if (header->nlmsg_type == RTM_NEWROUTE && selected != NULL &&
                     net_cfg_select_default_route(header, interface_index, selected) != OK)
            {
                goto done;
            }
        }

        if (remaining != 0)
        {
            errno = EPROTO;
            goto done;
        }
    }

done:
    saved_errno = errno;
    free(buffer);
    close(fd);
    errno = saved_errno;

    return result;
}

static int net_cfg_read_default_route(unsigned int interface_index, NetCfgDefaultRoute *selected)
{
    NetCfgRouteMessage request = {0};

    memset(selected, 0, sizeof(*selected));

    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(request.route));
    request.header.nlmsg_type = RTM_GETROUTE;
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    request.route.rtm_family = AF_INET;

    return net_cfg_route_request(&request, interface_index, selected);
}

static int net_cfg_append_route_attribute(NetCfgRouteMessage *message, unsigned short type, uint32_t value)
{
    size_t offset = NLMSG_ALIGN(message->header.nlmsg_len);
    size_t attribute_size = RTA_LENGTH(sizeof(value));
    struct rtattr *attribute;

    if (offset + RTA_ALIGN(attribute_size) > sizeof(*message))
    {
        errno = EOVERFLOW;
        return ERROR;
    }

    attribute = (struct rtattr *)((unsigned char *)message + offset);
    attribute->rta_type = type;
    attribute->rta_len = (unsigned short)attribute_size;

    memcpy(RTA_DATA(attribute), &value, sizeof(value));

    message->header.nlmsg_len = (unsigned int)(offset + RTA_ALIGN(attribute_size));

    return OK;
}

/* 清除该接口原有的普通 IPv4 默认路由，再添加指定网关。 */
static int net_cfg_set_default_gateway(const char *interface_name, uint32_t gateway, uint32_t metric)
{
    unsigned int interface_index = if_nametoindex(interface_name);
    NetCfgRouteMessage request = {0};

    if (interface_index == 0)
    {
        return ERROR;
    }

    for (;;)
    {
        NetCfgDefaultRoute old_route;

        if (net_cfg_read_default_route(interface_index, &old_route) != OK)
        {
            return ERROR;
        }

        if (!old_route.found)
        {
            break;
        }

        old_route.message.header.nlmsg_type = RTM_DELROUTE;
        old_route.message.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;

        if (net_cfg_route_request(&old_route.message, interface_index, NULL) != OK && errno != ESRCH)
        {
            return ERROR;
        }
    }

    /* 网关为 0，表示清除默认路由后不再添加。 */
    if (gateway == 0)
    {
        return OK;
    }

    request.header.nlmsg_len = NLMSG_LENGTH(sizeof(request.route));
    request.header.nlmsg_type = RTM_NEWROUTE;
    request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_EXCL;

    request.route.rtm_family = AF_INET;
    request.route.rtm_table = RT_TABLE_MAIN;
    request.route.rtm_protocol = RTPROT_BOOT;
    request.route.rtm_scope = RT_SCOPE_UNIVERSE;
    request.route.rtm_type = RTN_UNICAST;

    if (net_cfg_append_route_attribute(&request, RTA_GATEWAY, gateway) != OK ||
        net_cfg_append_route_attribute(&request, RTA_OIF, interface_index) != OK ||
        net_cfg_append_route_attribute(&request, RTA_PRIORITY, metric) != OK)
    {
        return ERROR;
    }

    return net_cfg_route_request(&request, interface_index, NULL);
}

/* 未配置默认网关时返回成功，*gateway 为 0，即 0.0.0.0。 */
int net_cfg_get_gateway(const char *interface_name, uint32_t *gateway)
{
    unsigned int interface_index;
    NetCfgDefaultRoute selected;

    if (interface_name == NULL || gateway == NULL)
    {
        errno = EINVAL;
        return ERROR;
    }

    interface_index = if_nametoindex(interface_name);

    if (interface_index == 0 || net_cfg_read_default_route(interface_index, &selected) != OK)
    {
        return ERROR;
    }

    *gateway = selected.found ? selected.gateway : 0;

    return OK;
}

int net_cfg_apply_settings(int index, const NetPortConfig *config)
{
    const char *interface_name = net_cfg_interface_name(index);
    uint32_t metric = 100U + (unsigned int)index * 100U;

    if (index < 0 || index >= APP_LAN_COUNT || interface_name == NULL || config == NULL ||
        config->mode != IP_MODE_STATIC ||
        net_cfg_validate_static_settings(config->ip, config->mask, config->gateway) != OK)
    {
        errno = EINVAL;
        return ERROR;
    }

    if (net_cfg_set_ipv4(interface_name, config->ip, &config->mask) != OK)
    {
        LOG_ERROR("LAN%d address apply failed: %s\n", index + 1, strerror(errno));
        return ERROR;
    }

    if (net_cfg_set_default_gateway(interface_name, config->gateway, metric) != OK)
    {
        LOG_ERROR("LAN%d gateway apply failed: %s\n", index + 1, strerror(errno));
        return ERROR;
    }

    LOG_INFO("LAN%d applied: interface=%s metric=%u\n", index + 1, interface_name, (unsigned int)metric);

    return OK;
}
