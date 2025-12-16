/*
 * Advanced ICMP Pinger / UDP Flood Simulator (Windows) 
 * Features: High Precision Timing, Anti-Burst, Micro-Batching, Graceful Exit
 * Compiler: MSVC (Visual Studio) or MinGW
 */

#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
#include <conio.h>
#include <math.h>

// 链接必要的库
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "winmm.lib")

// --- 宏定义 ---
#define ICMP_ECHO 8
#define ICMP_ECHOREPLY 0
#define MAX_PACKET_SIZE 65535
#define MAX_CATCHUP_MS 50    // 最大允许追赶的时间窗口 (ms)
#define MAX_SLEEP_SAFETY_MS 200 // 最大允许单次休眠时间，防止计算异常导致睡死

// --- 数据结构 ---

// IP 头部
typedef struct {
    unsigned char  ver_ihl;
    unsigned char  tos;
    unsigned short total_len;
    unsigned short id;
    unsigned short flags_fo;
    unsigned short ttl_proto_cksum;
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

typedef struct {
    LARGE_INTEGER frequency;
    LARGE_INTEGER start_time;
    double interval_ticks;
    long long packets_sent_logical;
    int batch_counter;
    long long max_catchup_ticks;
    long long max_wait_safety_ticks;
} Pacer;

// --- 全局变量 ---
// 使用 volatile 确保多线程可见性
volatile long g_packets_sent = 0; // 成功进入网卡缓冲区的包
volatile long g_packets_blocked = 0; // 因缓冲区满被系统拒绝的包
volatile long g_packets_recv = 0;
volatile int  g_running = 1;

struct sockaddr_in dest_addr;
char *g_target_ip_str;
int g_packet_size;
int g_total_size;
int g_pps_target;
unsigned short g_id;
SOCKET g_sock = INVALID_SOCKET;

// --- Ctrl+C 处理句柄 ---
BOOL WINAPI ConsoleHandler(DWORD signal) {
    if (signal == CTRL_C_EVENT || signal == CTRL_BREAK_EVENT || signal == CTRL_CLOSE_EVENT) {
        printf("\n\n[!] Ctrl+C Detected. Stopping gracefully...\n");
        g_running = 0; // 通知线程退出
        return TRUE;   // 告诉系统我们已经处理了信号，不要直接强杀
    }
    return FALSE;
}

// --- 辅助函数：校验和 ---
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

// --- Pacer 实现 ---
void Pacer_Init(Pacer *p, int packets_per_second) {
    QueryPerformanceFrequency(&p->frequency);
    QueryPerformanceCounter(&p->start_time);
    p->packets_sent_logical = 0;
    p->batch_counter = 0;

    if (packets_per_second > 0) {
        p->interval_ticks = (double)p->frequency.QuadPart / packets_per_second;
    } else {
        p->interval_ticks = 0;
    }

    p->max_catchup_ticks = (p->frequency.QuadPart / 1000) * MAX_CATCHUP_MS;
    // 设定最大等待时间安全阀，防止数学计算异常导致线程卡死
    p->max_wait_safety_ticks = (p->frequency.QuadPart / 1000) * MAX_SLEEP_SAFETY_MS;

    timeBeginPeriod(1);
}

void Pacer_Destroy(Pacer *p) {
    timeEndPeriod(1);
}

void Pacer_Wait(Pacer *p, int batch_size) {
    if (p->interval_ticks <= 0) return;

    p->batch_counter++;
    if (p->batch_counter < batch_size) {
        p->packets_sent_logical++; 
        return;
    }
    
    p->batch_counter = 0;
    p->packets_sent_logical++;

    long long offset = (long long)(p->packets_sent_logical * p->interval_ticks);
    long long target_time = p->start_time.QuadPart + offset;

    LARGE_INTEGER current;
    QueryPerformanceCounter(&current);
    long long wait_ticks = target_time - current.QuadPart;

    // --- 异常时间处理 ---
    
    // 情况1: 系统严重卡顿 (wait_ticks 极小负数) -> 重置时间轴
    if (wait_ticks < -p->max_catchup_ticks) {
        p->start_time.QuadPart = current.QuadPart - offset;
        wait_ticks = 0;
    }
    
    // 情况2: 计算异常或时钟跳变 (wait_ticks 极大正数) -> 强制不等待，防止发包为0
    // 如果算出需要等待超过 200ms，说明逻辑肯定错了（对于高频发包来说），直接跳过等待
    if (wait_ticks > p->max_wait_safety_ticks) {
        // 同样重置时间轴，防止后续一直错
        p->start_time.QuadPart = current.QuadPart - offset;
        wait_ticks = 0;
    }

    long long sleep_threshold = (p->frequency.QuadPart / 1000) * 2; // 2ms

    while (wait_ticks > 0) {
        if (wait_ticks > sleep_threshold) {
            Sleep(1); 
        } else {
            #ifdef _MSC_VER
            _mm_pause();
            #endif
        }
        QueryPerformanceCounter(&current);
        wait_ticks = target_time - current.QuadPart;
    }
}

// --- 发送线程 ---
unsigned __stdcall SenderThread(void *arg) {
    // 1. 绑定线程到 CPU Core 1 (防止核心切换带来的缓存抖动)
    SetThreadAffinityMask(GetCurrentThread(), (1 << 1)); 

    char *send_buf = (char *)malloc(g_total_size);
    if (!send_buf) return 1;

    // 填充 Payload
    memset(send_buf + sizeof(ICMP_HDR), 'X', g_packet_size);
    
    ICMP_HDR *icmp_hdr = (ICMP_HDR *)send_buf;
    icmp_hdr->icmp_type = ICMP_ECHO;
    icmp_hdr->icmp_code = 0;
    icmp_hdr->icmp_id = g_id;
    icmp_hdr->icmp_seq = 0;

    // 初始化 Pacer
    Pacer pacer;
    Pacer_Init(&pacer, g_pps_target);

    // 动态计算 Batch Size
    // 策略：低速精准，高速吞吐
    int batch_size = 1;
    if (g_pps_target > 5000) batch_size = 4;
    if (g_pps_target > 50000) batch_size = 10;
    if (g_pps_target == 0) batch_size = 1;

    unsigned short seq_no = 0;

    while (g_running) {
        Pacer_Wait(&pacer, batch_size);

        icmp_hdr->icmp_seq = seq_no++;
        icmp_hdr->icmp_cksum = 0;
        icmp_hdr->icmp_cksum = checksum((unsigned short *)send_buf, g_total_size);

        int sent = sendto(g_sock, send_buf, g_total_size, 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        
        if (sent != SOCKET_ERROR) {
            // 使用 Interlocked 保证原子性
            InterlockedIncrement(&g_packets_sent);
        } else {
            // 统计被阻塞的包
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
                InterlockedIncrement(&g_packets_blocked);
                // 缓冲区满时，稍作歇息，避免 CPU 空转 100% 却发不出包
                Sleep(0);
            }
        }
    }

    Pacer_Destroy(&pacer);
    free(send_buf);
    return 0;
}

// --- 接收线程 ---
unsigned __stdcall ReceiverThread(void *arg) {
    // 绑定到 CPU Core 2 (与发送分开)
    SetThreadAffinityMask(GetCurrentThread(), (1 << 2));

    char recv_buf[MAX_PACKET_SIZE];
    int addr_len = sizeof(struct sockaddr_in);
    struct sockaddr_in src_addr;

    // 设置接收超时，避免 g_running 变 0 后无法从 recvfrom 退出
    int timeout = 500;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, (char*)&timeout, sizeof(timeout));

    while (g_running) {
        int n = recvfrom(g_sock, recv_buf, sizeof(recv_buf), 0, (struct sockaddr *)&src_addr, &addr_len);
        
        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            // 超时继续循环检查 g_running
            if (err == WSAETIMEDOUT) continue;
            if (err == WSAEINTR || err == WSAENOTSOCK || err == WSAESHUTDOWN) break;
            if (err == WSAECONNRESET) continue; 
            continue; 
        }

        IP_HDR *ip_hdr = (IP_HDR *)recv_buf;
        int ip_header_len = (ip_hdr->ver_ihl & 0x0F) * 4;

        if (n < ip_header_len + (int)sizeof(ICMP_HDR)) continue;

        ICMP_HDR *icmp_hdr = (ICMP_HDR *)(recv_buf + ip_header_len);

        if (icmp_hdr->icmp_type == ICMP_ECHOREPLY && icmp_hdr->icmp_id == g_id) {
            InterlockedIncrement(&g_packets_recv);
        }
    }
    return 0;
}

// --- 主程序 ---
int main(int argc, char *argv[]) {
    // [修正] 注册 Ctrl+C 处理程序
    if (!SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {
        printf("Error: Could not set control handler\n"); 
        return 1;
    }

    if (argc != 4) {
        printf("Usage: %s <IP> <Size> <PPS>\n", argv[0]);
        return 1;
    }

    g_target_ip_str = argv[1];
    g_packet_size = atoi(argv[2]);
    g_pps_target = atoi(argv[3]);
    g_total_size = sizeof(ICMP_HDR) + g_packet_size;
    g_id = (unsigned short)GetCurrentProcessId();

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    g_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (g_sock == INVALID_SOCKET) {
        printf("Error: Need Administrator privileges.\n");
        return 1;
    }

    int buf_size = 8 * 1024 * 1024; // 增大到 8MB
    setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, (char*)&buf_size, sizeof(buf_size));
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (char*)&buf_size, sizeof(buf_size));
    
    // 设置非阻塞模式，防止发送线程在 sendto 处无限等待
    u_long mode = 1;
    ioctlsocket(g_sock, FIONBIO, &mode);

    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = inet_addr(g_target_ip_str);

    printf("Pinging %s with %d bytes data @ %d PPS\n", g_target_ip_str, g_packet_size, g_pps_target);
    printf("Press 'Ctrl+C' to Stop.\n\n");

    HANDLE hSender = (HANDLE)_beginthreadex(NULL, 0, SenderThread, NULL, 0, NULL);
    HANDLE hReceiver = (HANDLE)_beginthreadex(NULL, 0, ReceiverThread, NULL, 0, NULL);

    if (hSender) SetThreadPriority(hSender, THREAD_PRIORITY_TIME_CRITICAL);
    if (hReceiver) SetThreadPriority(hReceiver, THREAD_PRIORITY_HIGHEST);

    long last_sent = 0;
    long last_blocked = 0;
    long last_recv = 0;

    while (g_running) {
        Sleep(1000);

        // 使用原子操作读取当前值，防止读取过程中数据撕裂
        long curr_sent = InterlockedExchangeAdd(&g_packets_sent, 0);
        long curr_blocked = InterlockedExchangeAdd(&g_packets_blocked, 0);
        long curr_recv = InterlockedExchangeAdd(&g_packets_recv, 0);

        long pps_sent = curr_sent - last_sent;
        long pps_blocked = curr_blocked - last_blocked;
        long pps_recv = curr_recv - last_recv;

        last_sent = curr_sent;
        last_blocked = curr_blocked;
        last_recv = curr_recv;

        float loss = 0.0f;
        if (pps_sent > 0) {
            loss = (1.0f - ((float)pps_recv / (float)pps_sent)) * 100.0f;
            if (loss < 0) loss = 0;
        }

        // 统计显示增加 "Block" 字段
        // 如果 Block 很高，说明网卡/OS 发送缓冲区满了，不是程序卡死，而是物理瓶颈
        printf("\rTx: %-6ld | Blocked: %-5ld | Rx: %-6ld | Loss: %5.1f%% | Total: %ld ", 
               pps_sent, pps_blocked, pps_recv, loss, curr_sent);
        
        // 强制刷新缓冲区，防止界面假死看似卡住
        fflush(stdout); 
    }

    printf("\n\nStopping...\n");
    closesocket(g_sock); // 关闭 socket 会中断 recvfrom

    WaitForSingleObject(hSender, 2000);
    WaitForSingleObject(hReceiver, 2000);
    CloseHandle(hSender);
    CloseHandle(hReceiver);
    WSACleanup();

    return 0;
}