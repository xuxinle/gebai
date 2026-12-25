#!/bin/sh
# 由 `st init` 生成：把霜天框架的工具链与参数固定下来，便于直接构建/运行。
# 交叉编译：./build.sh --toolchain=mingw
set -e
ST="${ST:-D:/code/gebai-pro/shuangtian/build/bin/st}"
"$ST" build jianpu "$@"
