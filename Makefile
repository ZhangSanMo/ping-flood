CC = gcc
BUILD_DIR = build
TARGET = $(BUILD_DIR)/ping-flood.exe

CFLAGS = -Wall -Wextra -g
LDFLAGS = -lws2_32 -lwinmm

# 自动发现 src 目录下的所有 .c 源文件
SRC = $(wildcard src/*.c)
# 将 .o 目标文件的输出路径指向 build 目录
OBJ = $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRC))

.PHONY: all clean

all: $(TARGET)

# 链接规则，生成最终可执行文件
$(TARGET): $(OBJ)
	$(CC) $^ $(LDFLAGS) -o $@

# 编译规则：将 src/%.c 编译为 build/%.o
# 使用“order-only prerequisite”确保在编译前创建 build 目录
$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# 目录创建规则
$(BUILD_DIR):
	mkdir $(BUILD_DIR)

# 清理规则 (兼容 Windows CMD)
clean:
	-del $(TARGET) 2>NUL
	-if exist $(BUILD_DIR) rmdir /S /Q $(BUILD_DIR)
