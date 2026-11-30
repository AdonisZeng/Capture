#pragma once
// 崩溃转储：未处理异常时把现场写成 minidump + 同名说明文本，下次启动提示用户。
//
// 设计约束（改代码前务必先看）：
// - 崩溃处理器只允许「栈上缓冲 + 少量不分配内存的 Win32 调用」：
//   不 new/malloc、不拼 std::wstring、不等锁、不调 LOG_*。
//   日志锁与堆状态在崩溃时刻都可能是坏的，任何一次等待都会让进程卡死在退出之前。
// - 转储与说明文件都落在 DataSubDir(L"log") 下，文件名为 crash_yyyyMMdd_HHmmss.dmp/.txt；
//   文件名里的时间戳字典序即时间序，取最新一份、清理旧份都只靠文件名排序，不看文件时间。
// - 提示过一次的转储会加上 seen_ 前缀，避免每次启动重复打扰。
#include <string>

// 安装顶层未处理异常过滤器（SetUnhandledExceptionFilter），入口处尽早调用一次。
// 只接管「未处理」异常，不注册 VEH：后者会介入所有线程的每一次异常，干扰调试器。
void InstallCrashHandler();

// 启动时调用一次：log 目录下有未提示过的 crash_*.dmp 时，取最新的一份并返回 true。
// 出参是「改名之后真实存在的路径」（已加 seen_ 前缀，调用方可直接打开）；
// 说明文件缺失时 txtPath 为空串。没有可提示的转储时返回 false，且不改动出参。
bool TakeCrashReport(std::wstring& dmpPath, std::wstring& txtPath);

// 只保留最近 keep 份转储（按文件名里的时间戳排序），更旧的 dmp 连同同名 .txt 一并删除。
// keep <= 0 时按 10 处理；删除失败（被调试器占用等）不影响其余文件。
void CleanupCrashDumps(int keep);
