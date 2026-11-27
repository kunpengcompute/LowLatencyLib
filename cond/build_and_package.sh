#!/bin/bash
#******************************************************************************
# Copyright (c) 2026 Huawei Technologies Co., Ltd.
# LowLatencyLib is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
# See the Mulan PSL v2 for more details.
#******************************************************************************

GREEN="\033[0;32m"
RED="\033[0;31m"
YELLOW="\033[1;33m"
NC="\033[0m"

print_title() {
    echo -e "${YELLOW}========================================${NC}"
    echo -e "${YELLOW}  $1${NC}"
    echo -e "${YELLOW}========================================${NC}"
}

cd "$(dirname "$0")"

print_title "开始构建和打包"

print_title "清理编译产物"
make clean
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ 清理完成${NC}"
else
    echo -e "${RED}✗ 清理失败${NC}"
    exit 1
fi

print_title "编译正常版本 (liblowlatcond.so)"
make BUILD_TYPE=Release
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ 正常版本编译成功${NC}"
else
    echo -e "${RED}✗ 正常版本编译失败${NC}"
    exit 1
fi

print_title "编译调试版本 (liblowlatcond_debug.so)"
make BUILD_TYPE=Debug
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ 调试版本编译成功${NC}"
else
    echo -e "${RED}✗ 调试版本编译失败${NC}"
    exit 1
fi

print_title "编译Trace版本 (liblowlatcond_trace.so)"
make BUILD_TYPE=Trace
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ Trace版本编译成功${NC}"
else
    echo -e "${RED}✗ Trace版本编译失败${NC}"
    exit 1
fi

print_title "编译ASAN版本 (liblowlatcond_asan.so)"
make BUILD_TYPE=ASAN
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ ASAN版本编译成功${NC}"
else
    echo -e "${RED}✗ ASAN版本编译失败${NC}"
    exit 1
fi

print_title "编译UBSAN版本 (liblowlatcond_ubsan.so)"
make BUILD_TYPE=UBSAN
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ UBSAN版本编译成功${NC}"
else
    echo -e "${RED}✗ UBSAN版本编译失败${NC}"
    exit 1
fi

if [ ! -f liblowlatcond.so ]; then
    echo -e "${RED}✗ 正常版本文件不存在${NC}"
    exit 1
fi

if [ ! -f liblowlatcond_debug.so ]; then
    echo -e "${RED}✗ 调试版本文件不存在${NC}"
    exit 1
fi

if [ ! -f liblowlatcond_trace.so ]; then
    echo -e "${RED}✗ Trace版本文件不存在${NC}"
    exit 1
fi

if [ ! -f ../LICENSE ]; then
    echo -e "${RED}✗ 许可证文件不存在：../LICENSE${NC}"
    exit 1
fi

print_title "打包库文件"
# Mulan PSL v2 第 4 条要求分发时随附许可证副本，故将 LICENSE 一并打入包中
tar -czf liblowlatcond.tar.gz liblowlatcond.so liblowlatcond_debug.so liblowlatcond_trace.so liblowlatcond_asan.so liblowlatcond_ubsan.so -C .. LICENSE
if [ $? -eq 0 ]; then
    echo -e "${GREEN}✓ 打包成功${NC}"
    echo -e "${GREEN}✓ 生成文件：liblowlatcond.tar.gz${NC}"
else
    echo -e "${RED}✗ 打包失败${NC}"
    exit 1
fi

print_title "打包内容"
tar -tzf liblowlatcond.tar.gz

print_title "构建和打包完成"
echo -e "${GREEN}✓ 所有操作完成${NC}"

print_title "生成的文件"
ls -lh liblowlatcond.so liblowlatcond_debug.so liblowlatcond_trace.so liblowlatcond_asan.so liblowlatcond_ubsan.so liblowlatcond.tar.gz