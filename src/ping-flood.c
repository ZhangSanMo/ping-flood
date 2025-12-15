/*
 * Advanced ICMP Pinger / UDP Flood Simulator (Windows)
 * Features: High Precision Timing, Anti-Burst, Micro-Batching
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
#define MAX_CATCHUP_MS 50   // 最大允许追赶的时间窗口 (ms)，超过则重置，防止爆发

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

// --- 终极定速器 (Pacer) ---
typedef struct {
    LARGE_INTEGER frequency;        // CPU 频率
    LARGE_INTEGER start_time;       // 任务起始时间
    double interval_ticks;          // 单包间隔 (Tick)
    long long packets_sent_logical; // 逻辑上已发送的包数 (用于计算时间)
    
    int batch_counter;              // 当前 Batch 已处理数量
    long long max_catchup_ticks;    // 防爆发阈值
} Pacer;

// --- 全局变量 ---
volatile long g_packets_sent = 0;
volatile long g_packets_recv = 0;
volatile int  g_running = 1;

// 配置参数
struct sockaddr_in dest_addr;
char *g_target_ip_str;
int g_packet_size;
int g_total_size;
int g_pps_target;
unsigned short g_id;
SOCKET g_sock = INVALID_SOCKET;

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

    // 计算最大追赶阈值 (Tick)
    p->max_catchup_ticks = (p->frequency.QuadPart / 1000) * MAX_CATCHUP_MS;

    // 全局提升 Sleep 精度
    timeBeginPeriod(1);
}

void Pacer_Destroy(Pacer *p) {
    timeEndPeriod(1);
}

// 核心等待函数
// batch_size: 本次批量发送的大小
void Pacer_Wait(Pacer *p, int batch_size) {
    // 全速模式直接返回
    if (p->interval_ticks <= 0) {
        return;
    }

    // --- 微批量逻辑 (Micro-Batching) ---
    // 只有当攒满一个 Batch 时，才检查时间
    p->batch_counter++;
    if (p->batch_counter < batch_size) {
        // 还没攒够，快速返回继续发
        p->packets_sent_logical++; 
        return;
    }
    
    // 攒够了，准备结算时间，并重置计数器
    p->batch_counter = 0;
    p->packets_sent_logical++; // 加上当前这一包

    // --- 时间同步逻辑 ---
    
    // 计算包含当前包在内，理论上应该到达的时间点
    // Target = Start + (Count * Interval)
    long long offset = (long long)(p->packets_sent_logical * p->interval_ticks);
    long long target_time = p->start_time.QuadPart + offset;

    LARGE_INTEGER current;
    QueryPerformanceCounter(&current);
    long long wait_ticks = target_time - current.QuadPart;

    // --- 防积压爆发 (Anti-Burst) ---
    // 如果 wait_ticks < -threshold，说明系统严重卡顿或掉速
    // 此时不要试图追赶，而是重置时间轴
    if (wait_ticks < -p->max_catchup_ticks) {
        // 重置策略：将 start_time 移动，使得 target_time == current_time
        // 也就是放弃过去的落后，从现在重新对齐
        p->start_time.QuadPart = current.QuadPart - offset;
        wait_ticks = 0;
    }

    // --- 混合等待 (Hybrid Wait) ---
    // 阈值：2ms。大于2ms使用 Sleep(1) 省电，小于2ms使用自旋
    long long sleep_threshold = (p->frequency.QuadPart / 1000) * 2;

    while (wait_ticks > 0) {
        if (wait_ticks > sleep_threshold) {
            Sleep(1); 
        } else {
            // 自旋 (Busy Wait)
            // 如果是 MSVC，使用 _mm_pause() 优化 CPU 流水线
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
    if (g_pps_target == 0) batch_size = 1; // 全速模式不需要 Batch wait 逻辑

    unsigned short seq_no = 0;

    while (g_running) {
        // --- 核心：定速控制 ---
        Pacer_Wait(&pacer, batch_size);

        // 更新包头
        icmp_hdr->icmp_seq = seq_no++;
        icmp_hdr->icmp_cksum = 0;
        icmp_hdr->icmp_cksum = checksum((unsigned short *)send_buf, g_total_size);

        // 发送
        int sent = sendto(g_sock, send_buf, g_total_size, 0, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
        
        if (sent != SOCKET_ERROR) {
            InterlockedIncrement(&g_packets_sent);
        } else {
            // 如果缓冲区满 (WSAEWOULDBLOCK)，轻轻让渡一下 CPU
            // 不要完全 Sleep(1)，否则高速下会掉速太快
            if (WSAGetLastError() == WSAEWOULDBLOCK) {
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

    while (g_running) {
        int n = recvfrom(g_sock, recv_buf, sizeof(recv_buf), 0, (struct sockaddr *)&src_addr, &addr_len);
        
        if (n == SOCKET_ERROR) {
            int err = WSAGetLastError();
            if (err == WSAEINTR || err == WSAENOTSOCK || err == WSAESHUTDOWN) break;
            if (err == WSAECONNRESET) continue; // 忽略不可达错误
            continue; 
        }

        // 简易解析
        IP_HDR *ip_hdr = (IP_HDR *)recv_buf;
        int ip_header_len = (ip_hdr->ver_ihl & 0x0F) * 4;

        if (n < ip_header_len + (int)sizeof(ICMP_HDR)) continue;

        ICMP_HDR *icmp_hdr = (ICMP_HDR *)(recv_buf + ip_header_len);

        // 过滤：只统计自己发的 Echo Reply
        if (icmp_hdr->icmp_type == ICMP_ECHOREPLY && icmp_hdr->icmp_id == g_id) {
            InterlockedIncrement(&g_packets_recv);
        }
    }
    return 0;
}

// --- 主程序 ---
int main(int argc, char *argv[]) {
    // 检查参数
    if (argc != 4) {
        printf("\n=== Advanced High-Precision Pinger ===\n");
        printf("Usage: %s <IP> <Size> <PPS>\n", argv[0]);
        printf("   IP:   Target IP Address\n");
        printf("   Size: Payload Size (bytes)\n");
        printf("   PPS:  Packets Per Second (0 for MAX SPEED)\n");
        printf("\nExample:\n");
        printf("   %s 192.168.1.1 64 1000    (Precision Mode)\n", argv[0]);
        printf("   %s 192.168.1.1 64 50000   (Stress Mode)\n", argv[0]);
        return 1;
    }

    g_target_ip_str = argv[1];
    g_packet_size = atoi(argv[2]);
    g_pps_target = atoi(argv[3]);
    g_total_size = sizeof(ICMP_HDR) + g_packet_size;
    g_id = (unsigned short)GetCurrentProcessId();

    if (g_packet_size < 0 || g_packet_size > 65000) {
        printf("Error: Invalid packet size.\n");
        return 1;
    }

    // Winsock 初始化
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        printf("Error: WSAStartup failed.\n");
        return 1;
    }

    // 创建 RAW Socket (需要管理员权限)
    g_sock = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (g_sock == INVALID_SOCKET) {
        printf("Error: Could not create RAW socket. Error Code: %d\n", WSAGetLastError());
        printf("Hint: Please run this program as Administrator.\n");
        WSACleanup();
        return 1;
    }

    // --- 关键优化：大幅增加内核缓冲区 ---
    // 默认缓冲区太小，不足以支撑高速发包或瞬时流量
    int buf_size = 4 * 1024 * 1024; // 4MB
    setsockopt(g_sock, SOL_SOCKET, SO_SNDBUF, (char*)&buf_size, sizeof(buf_size));
    setsockopt(g_sock, SOL_SOCKET, SO_RCVBUF, (char*)&buf_size, sizeof(buf_size));

    // 设置目标
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_addr.s_addr = inet_addr(g_target_ip_str);
    if (dest_addr.sin_addr.s_addr == INADDR_NONE) {
        printf("Error: Invalid IP address.\n");
        return 1;
    }

    printf("--- Test Configuration ---\n");
    printf("Target IP:    %s\n", g_target_ip_str);
    printf("Packet Size:  %d bytes (+IP/ICMP headers)\n", g_packet_size);
    printf("Target PPS:   %d %s\n", g_pps_target, g_pps_target == 0 ? "(MAX SPEED)" : "");
    printf("Process ID:   %d\n", g_id);
    printf("Buffer Size:  4 MB\n");
    printf("\n[Press 'ESC' to Stop]\n\n");

    // 启动线程
    HANDLE hSender = (HANDLE)_beginthreadex(NULL, 0, SenderThread, NULL, 0, NULL);
    HANDLE hReceiver = (HANDLE)_beginthreadex(NULL, 0, ReceiverThread, NULL, 0, NULL);

    // 提升发送线程优先级，确保不被 UI 或其他低优先级任务打断
    if (hSender) SetThreadPriority(hSender, THREAD_PRIORITY_TIME_CRITICAL);
    if (hReceiver) SetThreadPriority(hReceiver, THREAD_PRIORITY_HIGHEST);

    long last_sent = 0;
    long last_recv = 0;

    // 监控循环
    while (g_running) {
        // 简单的非阻塞键盘检测
        if (_kbhit()) {
            int ch = _getch();
            if (ch == 27) { // ESC
                g_running = 0;
                break;
            }
        }

        Sleep(1000); // 采样间隔 1s

        long curr_sent = g_packets_sent;
        long curr_recv = g_packets_recv;

        long sent_pps = curr_sent - last_sent;
        long recv_pps = curr_recv - last_recv;

        last_sent = curr_sent;
        last_recv = curr_recv;

        // 丢包率计算 (近似值)
        float loss = 0.0f;
        if (sent_pps > 0) {
            loss = (1.0f - ((float)recv_pps / (float)sent_pps)) * 100.0f;
        }
        if (loss < 0) loss = 0.0f; 

        // 格式化输出
        printf("\r\n[STATS] Tx: %-7ld pps | Rx: %-7ld pps | Loss: %5.1f%% | Total Sent: %ld   ", 
               sent_pps, recv_pps, loss, curr_sent);
    }

    printf("\n\nStopping threads...\n");
    
    // 关闭 Socket 会强制唤醒阻塞中的 recvfrom
    closesocket(g_sock);

    WaitForSingleObject(hSender, 2000);
    WaitForSingleObject(hReceiver, 2000);
    CloseHandle(hSender);
    CloseHandle(hReceiver);

    WSACleanup();
    printf("Done.\n");

    return 0;
}