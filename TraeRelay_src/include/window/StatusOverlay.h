#pragma once
#include <thread>
#include <atomic>

namespace overlay {
// 启动悬浮状态标签：跟随 TRAE 窗口，检测 system.md 决定绿/灰。
// exe 启动时调用一次；线程随进程退出而结束。
void startStatusOverlay();
void stopStatusOverlay();
} // namespace overlay
