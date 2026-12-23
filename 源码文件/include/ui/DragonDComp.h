#pragma once
#include <windows.h>

namespace ui::dragon_dcomp {

struct Anim; // 不透明句柄

// 把奶龙动画绑到现有窗口的 DComp 合成层（不建新窗口，进程零唤醒）
// host: 承载窗口（pageStatus_），bounds: 物理像素坐标（相对 host 客户区），resId: 横向 strip PNG 资源
Anim* create(HWND host, RECT bounds, int resId);

// 更新裁剪/位置（物理像素）
void move(Anim* a, RECT bounds);

// 显示/隐藏动画层
void show(Anim* a, bool visible);

// 销毁
void destroy(Anim* a);

} // namespace ui::dragon_dcomp
