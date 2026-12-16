@echo off
REM ============================================================
REM extract_claude_headers.bat
REM 从本地安装的 Claude Code 二进制中提取 anthropic-beta headers
REM 用法: 双击运行，或在命令行执行
REM
REM !! 注意 !! 本脚本只能看到 HEADER 层面的差异。
REM 中转站的“标准客户端”检测同时会看 BODY —— 2026-08-02 的
REM HTTP 400 "我们检测到您的客户端存在异常" 真因是请求体缺少顶层
REM metadata 字段，光对 header 永远查不出来。
REM 升级 Claude Code 之后请务必再跑一次抓真实请求的脚本:
REM     python scripts\capture_claude_request.py
REM 它会把官方客户端真正发出的 header + body 结构打印出来，
REM 拿去和 src\api\RemoteAPIClient.cpp 对齐。
REM ============================================================

setlocal enabledelayedexpansion

echo ============================================================
echo  Claude Code Beta Headers Extractor
echo ============================================================
echo.

REM --- 查找 Claude Code 安装路径 ---
set "CLAUDE_EXE="

REM 方法1: 通过 npm global
for /f "delims=" %%i in ('npm root -g 2^>nul') do set "NPM_ROOT=%%i"
if defined NPM_ROOT (
    if exist "%NPM_ROOT%\@anthropic-ai\claude-code\bin\claude.exe" (
        set "CLAUDE_EXE=%NPM_ROOT%\@anthropic-ai\claude-code\bin\claude.exe"
    )
)

REM 方法2: 通过 where 命令找到 claude
if not defined CLAUDE_EXE (
    for /f "delims=" %%i in ('where claude 2^>nul') do (
        if not defined CLAUDE_EXE set "CLAUDE_DIR=%%~dpi"
    )
    if defined CLAUDE_DIR (
        if exist "!CLAUDE_DIR!..\node_modules\@anthropic-ai\claude-code\bin\claude.exe" (
            set "CLAUDE_EXE=!CLAUDE_DIR!..\node_modules\@anthropic-ai\claude-code\bin\claude.exe"
        )
    )
)

REM 方法3: 常见路径
if not defined CLAUDE_EXE (
    if exist "C:\nvm4w\nodejs\node_modules\@anthropic-ai\claude-code\bin\claude.exe" (
        set "CLAUDE_EXE=C:\nvm4w\nodejs\node_modules\@anthropic-ai\claude-code\bin\claude.exe"
    )
)

if not defined CLAUDE_EXE (
    echo [ERROR] 找不到 Claude Code 安装路径
    echo 请确保已通过 npm install -g @anthropic-ai/claude-code 安装
    pause
    exit /b 1
)

echo [INFO] 找到 Claude Code: %CLAUDE_EXE%

REM --- 获取版本号 ---
for /f "tokens=2 delims=:" %%v in ('findstr /c:"\"version\"" "%CLAUDE_EXE%\..\..\package.json" 2^>nul') do (
    set "VERSION=%%v"
    set "VERSION=!VERSION: =!"
    set "VERSION=!VERSION:,=!"
    set "VERSION=!VERSION:"=!"
)
if defined VERSION (
    echo [INFO] 版本: %VERSION%
) else (
    echo [INFO] 版本: unknown
)
echo.

REM --- 使用 Git Bash 的 grep 提取 headers ---
REM 需要 Git for Windows (提供 grep)
set "GREP_CMD="
set "SORT_CMD="
if exist "C:\Program Files\Git\usr\bin\grep.exe" (
    set "GREP_CMD=C:\Program Files\Git\usr\bin\grep.exe"
    set "SORT_CMD=C:\Program Files\Git\usr\bin\sort.exe"
) else if exist "C:\Program Files (x86)\Git\usr\bin\grep.exe" (
    set "GREP_CMD=C:\Program Files (x86)\Git\usr\bin\grep.exe"
    set "SORT_CMD=C:\Program Files (x86)\Git\usr\bin\sort.exe"
)

if not defined GREP_CMD goto missing_grep
if not exist "%SORT_CMD%" goto missing_sort

REM --- 提取所有 beta header 格式的字符串 ---
set "OUTPUT_FILE=%~dp0claude_headers_latest.txt"

echo ============================================================> "%OUTPUT_FILE%"
echo Claude Code Beta Headers (auto-extracted)>> "%OUTPUT_FILE%"
echo Extracted: %date% %time%>> "%OUTPUT_FILE%"
if defined VERSION echo Version: %VERSION%>> "%OUTPUT_FILE%"
echo ============================================================>> "%OUTPUT_FILE%"
echo.>> "%OUTPUT_FILE%"

echo [INFO] 正在从二进制中提取 headers...
echo.

REM 使用 grep -oE 提取日期格式的 beta headers
"%GREP_CMD%" -oaE "[a-z]+-[a-z]+-[a-z]*-?20[0-9]{2}-[0-9]{2}-[0-9]{2}" "%CLAUDE_EXE%" 2>nul | "%SORT_CMD%" -u > "%TEMP%\raw_headers.txt"

REM 也提取 claude-code-YYYYMMDD 格式
"%GREP_CMD%" -oaE "claude-code-20[0-9]{6}" "%CLAUDE_EXE%" 2>nul | "%SORT_CMD%" -u >> "%TEMP%\raw_headers.txt"

REM 去重并排序
"%SORT_CMD%" -u "%TEMP%\raw_headers.txt" > "%TEMP%\unique_headers.txt"

echo --- Beta Header Candidates (from binary) --->> "%OUTPUT_FILE%"
echo.>> "%OUTPUT_FILE%"

set "COUNT=0"
for /f "usebackq delims=" %%h in ("%TEMP%\unique_headers.txt") do (
    set /a COUNT+=1
    echo   %%h
    echo %%h>> "%OUTPUT_FILE%"
)

echo.>> "%OUTPUT_FILE%"
echo --- Total: %COUNT% headers found --->> "%OUTPUT_FILE%"
echo.>> "%OUTPUT_FILE%"

REM --- 提取 rP() 定义块 (内部key -> header值 映射) ---
echo.
echo --- Key Mapping (internal_key -^> header_value) --->> "%OUTPUT_FILE%"
echo.>> "%OUTPUT_FILE%"

REM 提取包含 rP("key","value") 的代码段
"%GREP_CMD%" -oaP "rP\(\"[a-z_]+\",\"[a-z0-9-]+\"" "%CLAUDE_EXE%" 2>nul | "%SORT_CMD%" -u > "%TEMP%\key_map.txt"

if exist "%TEMP%\key_map.txt" (
    for /f "usebackq delims=" %%m in ("%TEMP%\key_map.txt") do (
        echo %%m>> "%OUTPUT_FILE%"
    )
)

echo.
echo ============================================================
echo [DONE] 结果已保存到: %OUTPUT_FILE%
echo ============================================================
echo.

echo --- Active Headers (verified by local mock API) --->> "%OUTPUT_FILE%"
python "%~dp0scripts\capture_claude_request.py" --headers-only>> "%OUTPUT_FILE%"
if errorlevel 1 goto capture_failed

type "%OUTPUT_FILE%"

if /i "%~1"=="--no-pause" exit /b 0
pause
exit /b 0

:missing_grep
echo [ERROR] Git for Windows grep.exe is required
if /i "%~1"=="--no-pause" exit /b 1
pause
exit /b 1

:missing_sort
echo [ERROR] Git for Windows sort.exe is required
if /i "%~1"=="--no-pause" exit /b 1
pause
exit /b 1

:capture_failed
echo [ERROR] Live header capture failed. See scripts\capture_claude_request.py
if /i "%~1"=="--no-pause" exit /b 1
pause
exit /b 1
