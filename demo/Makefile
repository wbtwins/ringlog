# 外部项目引用示例
#
# 演示「头文件 + 静态库 + 配置文件」三件套的接入方式。
# 默认从上一级目录取库；也可指向已安装的位置：
#   make RINGLOG_INC=/usr/local/include RINGLOG_LIB=/usr/local/lib

CC          ?= cc
CFLAGS      ?= -std=c99 -O2 -Wall -Wextra -pedantic
RINGLOG_INC ?= ..
RINGLOG_LIB ?= ..

demo: main.c $(RINGLOG_LIB)/libringlog.a
	$(CC) $(CFLAGS) -I$(RINGLOG_INC) -o $@ main.c -L$(RINGLOG_LIB) -lringlog

# 一键演示：构建库 → 构建 demo → 用仓库里的配置跑一遍
run: demo
	cp ../ringlog.json ./ringlog.json
	sed -i 's#/var/log/app.log#./demo.log#' ringlog.json
	./demo ringlog.json
	@echo "--- 生成的文件 ---"
	@ls -l demo.log* 2>/dev/null || true

clean:
	rm -f demo ringlog.json demo.log demo.log.[0-9]*

.PHONY: run clean
