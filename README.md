# ⚡ Advanced High-Precision ICMP Pinger (Windows)

[![Platform](https://img.shields.io/badge/Platform-Windows-blue.svg)](https://www.microsoft.com/windows)
[![Language](https://img.shields.io/badge/Language-C-orange.svg)](https://en.wikipedia.org/wiki/C_(programming_language))
[![License](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

**[English](#english) | [中文](#chinese)**

---

<a name="english"></a>
## 📖 English Description

### Introduction
This is a lightweight, high-performance network stress testing tool designed for **Embedded Systems Development** and **Network Stability Testing**. 

Unlike the standard `ping` command, this tool allows you to:
1.  **Control Packet Rate (PPS)** precisely (e.g., exactly 1000 packets per second).
2.  **Generate High Load** to stress test network stacks (NIC drivers, buffers, interrupt handling).
3.  **Monitor Packet Loss & Congestion** in real-time.

It uses **Raw Sockets** and a custom **Hybrid Spin-Wait Pacer** to achieve microsecond-level timing precision on Windows, bypassing the limitations of the standard system timer.

### ✨ Key Features
*   **High Precision Timing:** Uses `QueryPerformanceCounter` and Hybrid Busy-Wait/Sleep strategy for stable PPS.
*   **Anti-Burst Logic:** Prevents packet clumping (bursts) caused by OS scheduling jitter.
*   **Micro-Batching:** Automatically adjusts batch size for high-throughput scenarios (>50k PPS).
*   **Congestion Detection:** Distinguishes between "Sent Successfully" and "Blocked by OS/NIC" (Tx Buffer Full).
*   **CPU Affinity:** Binds sending and receiving threads to specific CPU cores to minimize cache misses.
*   **Graceful Exit:** Handles `Ctrl+C` correctly to close sockets and generate a final report.

### 🚀 Build & Compile

You can compile this single C file using **MSVC (Visual Studio)** or **MinGW/GCC**.

**Using MinGW (GCC):**
```bash
gcc main.c -o pinger.exe -lws2_32 -lwinmm -O2
```

**Using Visual Studio (Developer Command Prompt):**
```cmd
cl main.c /O2 /link ws2_32.lib winmm.lib
```

### 🛠 Usage

**Syntax:**
```bash
pinger.exe <Target_IP> <Packet_Size> <Target_PPS>
```

*   `Target_IP`: The destination IP address.
*   `Packet_Size`: Size of the ICMP payload in bytes (e.g., 64, 1400).
*   `Target_PPS`: Packets Per Second. Set to `0` for **Maximum Speed** (Flood Mode).

**Examples:**

1.  **Precision Test (Simulate VoIP/Control Traffic):**
    Send 64-byte packets at exactly 1000 PPS.
    ```bash
    pinger.exe 192.168.1.100 64 1000
    ```

2.  **Stress Test (Throughput Test):**
    Flood with large packets (1400 bytes) at maximum speed.
    ```bash
    pinger.exe 192.168.1.100 1400 0
    ```

### 📊 Understanding Output
```text
Tx: 50000  | Blocked: 200   | Rx: 49800  | Loss: 0.4% | Total: 1500000
```
*   **Tx:** Packets successfully sent to the network driver.
*   **Blocked:** Packets dropped by the OS because the send buffer was full (Network Congestion).
*   **Rx:** Echo Replies received.
*   **Loss:** Calculated packet loss rate.

---

<a name="chinese"></a>
## 📖 中文说明

### 简介
这是一个专为**嵌入式开发**和**网络压力测试**设计的 Windows 高性能 ICMP 发包工具。

普通的 `ping` 命令无法控制发包频率，而专业的测试仪（如 Spirent）又过于昂贵。本项目利用 Windows **Raw Socket** 和**高精度多媒体时钟**，实现了微秒级的发包控制。

### ✨ 核心特性
*   **高精度定速 (Pacer):** 采用 `QueryPerformanceCounter` + 自旋锁 (Spinlock) 混合等待策略，告别 `Sleep(1)` 的低精度问题。
*   **防爆发 (Anti-Burst):** 智能消除由操作系统调度引起的“数据包堆积”现象，输出流量更平滑。
*   **微批量处理 (Micro-Batching):** 在高负载下自动切换为批量发送模式，大幅降低 CPU 占用。
*   **阻塞检测:** 能够区分“网络丢包”和“本地网卡堵塞 (Blocked)”，帮助排查是网络问题还是发送端性能瓶颈。
*   **CPU 亲和性:** 强制绑定发送/接收线程到不同物理核心，减少上下文切换干扰。
*   **优雅退出:** 完美处理 `Ctrl+C` 信号，确保 Socket 正常关闭并输出最终统计。

### 🚀 编译方法

本项目依赖 `ws2_32` (Winsock) 和 `winmm` (多媒体时钟) 库。

**MinGW (GCC) 编译:**
```bash
gcc main.c -o pinger.exe -lws2_32 -lwinmm -O2
```

**Visual Studio (MSVC) 编译:**
```cmd
cl main.c /O2 /link ws2_32.lib winmm.lib
```

### 🛠 使用说明

**需要管理员权限运行 (Raw Socket 限制)**

**命令格式:**
```bash
pinger.exe <目标IP> <包大小> <PPS目标>
```

*   `目标IP`: 测试目标的 IP 地址。
*   `包大小`: ICMP 数据载荷长度 (字节)。
*   `PPS目标`: 每秒发包数量 (Packets Per Second)。设为 `0` 代表**全速模式**。

**典型场景:**

1.  **稳定性/丢包率测试 (模拟传感器/控制信号):**
    以 1000 PPS 发送 64 字节小包。
    ```bash
    pinger.exe 192.168.1.100 64 1000
    ```

2.  **极限压力测试 (测试嵌入式协议栈健壮性):**
    全速发送 1024 字节大包，测试目标设备会不会死机或内存泄漏。
    ```bash
    pinger.exe 192.168.1.100 1024 0
    ```

### ❓ 常见问题 (FAQ)

**Q: 为什么显示 "Tx: 0"?**
A: 请确保你是以**管理员身份 (Run as Administrator)** 运行 CMD 或 PowerShell。Windows 创建 Raw Socket 必须拥有管理员权限。

**Q: "Blocked" 数量一直在增加?**
A: 这说明你设置的 PPS 超过了本机网卡或操作系统的处理极限，发送缓冲区满了。这不是程序的 Bug，而是物理瓶颈。

---

### ⚠️ Disclaimer / 免责声明
This tool is intended for **network testing and educational purposes only**. Using this tool to flood targets without authorization is illegal. The author assumes no responsibility for any misuse.

本工具仅供**网络测试和教学研究**使用。严禁用于非授权的拒绝服务攻击 (DoS)。由于使用不当造成的任何法律后果，作者不承担任何责任。