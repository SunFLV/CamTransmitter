#!/usr/bin/env bash
# 在 bash 里 source 这个文件来获得工具链环境：
#   source tools/env.sh
#
# 这些路径同时已经写进了用户级环境变量（JAVA_HOME / ANDROID_HOME / PATH），
# 所以 Cursor 和新的终端本来就能用；这个脚本只是让当前这个 shell 也立刻生效。

export JAVA_HOME='C:\Java\jdk-21'
export ANDROID_HOME='C:\Android'
export ANDROID_SDK_ROOT='C:\Android'

# Git Bash 用的是 POSIX 路径
export PATH="/c/Java/jdk-21/bin:/c/Android/platform-tools:/c/Android/cmdline-tools/latest/bin:$PATH"

echo "JAVA_HOME    = $JAVA_HOME"
echo "ANDROID_HOME = $ANDROID_HOME"
java -version 2>&1 | head -1
adb version 2>&1 | head -1
