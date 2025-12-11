#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h> // for _beginthreadex

#pragma comment(lib, "ws2_32.lib")

// --- 数据结构定义 ---

// IP 头部 (用于解析接收到的包)
typedef struct {
    unsigned char  ver_ihl;        // 版本 (4 bit) + 首部长度 (4 bit)
    unsigned char  tos;
    unsigned short total_len;
    unsigned short id;
    unsigned short flags_fo;
    unsigned short ttl_proto_cksum; // 简化处理，包含 TTL, Protocol, Checksum
    unsigned int   src_addr;
    unsigned int   dest_addr;
} IP_HDR;

// ICMP 头部
typedef struct {
    unsigned char  icmp_type;
    unsigned char  icmp_code;
    unsigned short icmp_cksum;
    unsigned short icmp_id;
    unsigned short icmp_seq;
} ICMP_HDR;

#define ICMP_ECHO 8
#define ICMP_ECHOREPLY 0

// --- 全局变量 (用于线程间通信) ---

volatile long g_packets_sent = 0;   // 发送计数器
volatile long g_packets_recv = 0;   // 接收计数器
volatile int  g_running = 1;        // 程序运行标志

// 配置参数
char *target_ip_str;
struct sockaddr_in dest_addr;
int g_packet_size;     // 数据载荷大小
int g_total_size;      // 整个包大小
int g_interval;        // 发送间隔
unsigned short g_id;   // 本进程ID，用于识别自己的包

SOCKET g_sock = INVALID_SOCKET;

// --- 辅助函数 ---

unsigned short checksum(unsigned short *buffer, int size) {
    unsigned long cksum = 0;
    while (size > 1) {
        cksum += *buffer++;
        size -= sizeof(unsigned short);
    }
    if (size) {
        cksum += *(unsigned char *)buffer;
    }
    cksum = (cksum >> 16) + (cksum & 0xffff);
    cksum += (cksum >> 16);
    return (unsigned short)(~cksum);
}

// --- 发送线程函数 ---
unsigned __stdcall SenderThread(void *arg) {
    char *send_buf = (char *)malloc(g_total_size);
    if (!send_buf) return 1;

    // 填充固定数据
    memset(send_buf + sizeof(ICMP_HDR), 'X', g_packet_size);
    ICMP_HDR *icmp_hdr = (ICMP_HDR *)send_buf;
    unsigned short seq_no = 0;

    icmp_hdr->icmp_type = ICMP_ECHO;
    icmp_hdr->icmp_code = 0;
    icmp_hdr->icmp_id = g_id; 

    while (g_running) {
        icmp_hdr->icmp_seq = seq_no++;
        icmp_hdr->icmp_cksum = 0;
        icmp_hdr->icmp_cksum = checksum((unsigned short *)send_buf, g_total_size);

        int sent = sendto(g_sock, send_buf, g_total_size, 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        
        if (sent != SOCKET_ERROR) {
            InterlockedIncrement(&g_packets_sent); // 原子操作增加计数
        }

        // 速率控制
        if (g_interval > 0) Sleep(g_interval);
        // 如果 interval 为 0，则全速发送
    }

    free(send_buf);
    return 0;
}

// --- 接收线程函数 ---
unsigned __stdcall ReceiverThread(void *arg) {
    char recv_buf[65536]; // 最大 IP 包大小
    int addr_len = sizeof(struct sockaddr_in);
    struct sockaddr_in src_addr;

    while (g_running) {
        // 阻塞接收
        int n = recvfrom(g_sock, recv_buf, sizeof(recv_buf), 0, (struct sockaddr *)&src_addr, &addr_len);
        
        if (n == SOCKET_ERROR) {
            // 如果 socket 关闭或出错，退出循环
            if (WSAGetLastError() == WSAEINTR || WSAGetLastError() == WSAENOTSOCK) break;
            continue; 
        }

        // 解析 IP 头，找到 ICMP 起始位置
        IP_HDR *ip_hdr = (IP_HDR *)recv_buf;
        int ip_header_len = (ip_hdr->ver_ihl & 0x0F) * 4; // IHL 单位是 4字节

        if (n < ip_header_len + (int)sizeof(ICMP_HDR)) continue; // 包太短

        ICMP_HDR *icmp_hdr = (ICMP_HDR *)(recv_buf + ip_header_len);

        // 检查是否是 ICMP Echo Reply (Type 0) 且 ID 匹配本进程
        if (icmp_hdr->icmp_type == ICMP_ECHOREPLY && icmp_hdr->icmp_id == g_id) {
            InterlockedIncrement(&g_packets_recv); // 原子操作增加计数
        }
    }
    return 0;
}

// --- 主程序 ---
int main(int argc, char *argv[]) {
    if (argc != 4) {
        printf("Usage: ping_flood_monitor.exe <IP> <Size> <Interval_ms>\n");
        printf("Example: ping_flood_monitor.exe 192.168.1.1 64 10\n");
        return 1;
    }

    target_ip_str = argv[1];
    g_packet_size = atoi(argv[2]);
    g_interval = atoi(argv[3]);
    g_total_size = sizeof(ICMP_HDR) + g_packet_size;
    g_id = (unsigned short)GetCurrentProcessId();

    if (g_packet_size < 0 || g_packet_size > 65000) {
        printf("Invalid packet size.\n");
        return 1;
    }

    // Winsock 初始化
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    // 创建 RAW Socket
    g_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (g_sock == INVALID_SOCKET) {
        printf("Error: Could not create socket. Run as Administrator!\n");
        return 1;
    }

    // 设置目标地址
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = inet_addr(target_ip_str);

    // 设置接收超时，防止接收线程卡死 (可选)
    // int timeout = 1000;
    // setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));

    printf("--- Stress Test Monitoring Started ---\n");
    printf("Target: %s | Size: %d bytes | Interval: %d ms\n", target_ip_str, g_packet_size, g_interval);
    printf("Sending... (Press Ctrl+C to stop)\n\n");

    // 启动发送和接收线程
    HANDLE hSender = (HANDLE)_beginthreadex(NULL, 0, SenderThread, NULL, 0, NULL);
    HANDLE hReceiver = (HANDLE)_beginthreadex(NULL, 0, ReceiverThread, NULL, 0, NULL);

    long last_sent = 0;
    long last_recv = 0;

    // 主循环：每秒汇报统计信息
    while (1) {
        Sleep(1000);

        // 获取当前计数快照
        long curr_sent = g_packets_sent;
        long curr_recv = g_packets_recv;

        // 计算增量 (PPS)
        long sent_pps = curr_sent - last_sent;
        long recv_pps = curr_recv - last_recv;

        // 更新上次数据
        last_sent = curr_sent;
        last_recv = curr_recv;

        // 计算丢包率 (仅供参考，因网络延迟可能导致统计偏差)
        float loss = 0.0f;
        if (sent_pps > 0) {
            loss = (1.0f - ((float)recv_pps / (float)sent_pps)) * 100.0f;
            if (loss < 0) loss = 0.0f; // 收到上几秒的延迟包可能导致recv > sent
        }

        printf("[Total Sent: %-6ld] Send Rate: %-5ld pkts/s | Recv Rate: %-5ld pkts/s | Loss Est: %.1f%%\n",
               curr_sent, sent_pps, recv_pps, loss);
    }

    // 正常情况下无法到达这里，依靠 Ctrl+C 结束
    g_running = 0;
    WaitForSingleObject(hSender, 1000);
    WaitForSingleObject(hReceiver, 1000);
    closesocket(g_sock);
    WSACleanup();
    return 0;
}