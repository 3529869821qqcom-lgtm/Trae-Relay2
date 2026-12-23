#include "window/WindowController.h"
#include "app/Config.h"
#include "app/Service.h"
#include "common/Crypto.h"
#include "common/Log.h"
#include "accounts/Storage.h"
#include "accounts/UserProfile.h"
#include "ui/Dpi.h"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <filesystem>
#include <windowsx.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <random>

namespace ui {
using namespace visual;
// AboutPage.cpp：关于作者页链接点击
int hitAboutLink(int x, int y);
void openAboutLink(int index);
// DonatePage.cpp：捐赠页 QQ 号复制按钮
bool hitDonateCopy(int x, int y);
RECT donateCopyAnchor(HWND page);

namespace {
// 头像/挂件轮廓命中：查128x128 alpha掩码，白区(挂件实体)或头像圆圈内才算命中
bool hitAvatarFigure(int x, int y) {
    // 挂件绘制 bounds = (39,89,110,110)
    const int px = x - 39, py = y - 89;
    if (px < 0 || px >= 110 || py < 0 || py >= 110) return false;
    // 头像中心(94,144)半径26 → 相对挂件左上角(55,55)
    float adx = static_cast<float>(x - 94), ady = static_cast<float>(y - 144);
    if (adx * adx + ady * ady <= 26.f * 26.f) return true;
    // 查掩码
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HRSRC hrsrc = FindResourceW(inst, MAKEINTRESOURCEW(205), RT_RCDATA);
    if (!hrsrc) return false;
    HGLOBAL hmem = LoadResource(inst, hrsrc);
    if (!hmem) return false;
    const BYTE* mask = static_cast<const BYTE*>(LockResource(hmem));
    if (!mask || SizeofResource(inst, hrsrc) < 128 * 128) return false;
    int mx = px * 128 / 110, my = py * 128 / 110;
    return mask[my * 128 + mx] > 40;
}
void releaseCredentialNameFocus(HWND page, HWND target) {
    HWND focused = GetFocus();
    if (!focused || !page || GetParent(focused) != page) return;
    const int id = GetDlgCtrlID(focused);
    if (id >= IDC_CRED_NAME && id < IDC_CRED_NAME + CRED_PAGE_SIZE)
        SetFocus(target); // 触发已有 EN_KILLFOCUS 保存名称并移除编辑光标。
}
}

LRESULT WindowController::handlePageMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    int page = GetDlgCtrlID(hwnd) - kPageControlBase;
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintPage(hwnd, page);
        return 0;
    case WM_PRINTCLIENT:
        renderPageContent(reinterpret_cast<HDC>(wp), hwnd, page);
        return 0;
    case WM_MOUSEWHEEL: {
        short delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (page == PAGE_CHAT) {
            if (delta) scrollChat(delta > 0 ? -3 : 3);
            return 0;
        }
        if (page != PAGE_USAGE || usageRows_.empty()) break;
        if (delta) scrollUsageTo(usageScroll_ + (delta > 0 ? -2 : 2));
        return 0;
    }
    case WM_LBUTTONDOWN: {
        // 状态页：点击头像/奶龙挂件 → 触发打字动画
        if (page == PAGE_STATUS) {
            const UINT dpiValue = dpi::forWindow(hwnd);
            const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
            // 轮廓命中：查奶龙alpha掩码，贴合实际形状（含头像圆）
            if (hitAvatarFigure(x, y)) {
                avatarTalkAt_ = GetTickCount64();
                // 洗牌袋：袋空则装入 0~99 并重洗，每句只出现一次，全部走完才重来
                if (avatarTalkBag_.empty()) {
                    for (int i = 0; i < 100; ++i) avatarTalkBag_.push_back(i);
                    std::random_device rd;
                    std::mt19937 gen(rd());
                    std::shuffle(avatarTalkBag_.begin(), avatarTalkBag_.end(), gen);
                }
                avatarTalkIndex_ = avatarTalkBag_.back();
                avatarTalkBag_.pop_back();
                // 播放内嵌曼波音效（RCDATA 204），异步播放不阻塞 UI
                HINSTANCE inst = GetModuleHandleW(nullptr);
                if (HRSRC hrsrc = FindResourceW(inst, MAKEINTRESOURCEW(204), RT_RCDATA)) {
                    if (HGLOBAL hmem = LoadResource(inst, hrsrc)) {
                        void* data = LockResource(hmem);
                        DWORD size = SizeofResource(inst, hrsrc);
                        if (data && size > 0)
                            PlaySoundW(reinterpret_cast<LPCWSTR>(data), nullptr, SND_MEMORY | SND_ASYNC);
                    }
                }
                return 0;
            }
        }
        if (page == PAGE_CREDENTIALS) {
            releaseCredentialNameFocus(hwnd, hwnd);
            return 0;
        }
        if (page == PAGE_ABOUT) {
            const UINT dpiValue = dpi::forWindow(hwnd);
            const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
            int link = hitAboutLink(x, y);
            if (link >= 0) openAboutLink(link);
            return 0;
        }
        if (page == PAGE_DONATE) {
            const UINT dpiValue = dpi::forWindow(hwnd);
            const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
            if (hitDonateCopy(x, y)) {
                const std::wstring payload = L"1140184774";
                if (OpenClipboard(hwnd)) {
                    EmptyClipboard();
                    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (payload.size() + 1) * sizeof(wchar_t));
                    if (memory) {
                        memcpy(GlobalLock(memory), payload.c_str(), (payload.size() + 1) * sizeof(wchar_t));
                        GlobalUnlock(memory);
                        SetClipboardData(CF_UNICODETEXT, memory);
                    }
                    CloseClipboard();
                    showCopyToast(donateCopyAnchor(pageDonate_), L"QQ号复制成功！");
                    SetTimer(hwnd, kTimerCopyToast, 1600, nullptr);
                }
            }
            return 0;
        }
        if (page == PAGE_CHAT) {
            const UINT dpiValue = dpi::forWindow(hwnd);
            const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
            // 先判滚动条：命中轨道/滑块 → 开始拖动或翻页
            if (chatMaxScroll_ > 0 && chatThumbH_ > 0 &&
                x >= chatTrackX_ - 8 && x <= chatTrackX_ + chatTrackW_ + 8 &&
                y >= chatTrackY_ && y <= chatTrackY_ + chatTrackH_) {
                if (y >= chatThumbY_ && y < chatThumbY_ + chatThumbH_) {
                    chatDragAnchor_ = y - chatThumbY_;
                    chatDragging_ = true;
                    SetCapture(hwnd);
                } else {
                    // 点轨道：按页翻
                    chatAutoScroll_ = false;
                    int travel = chatTrackH_ - chatThumbH_;
                    int delta = (y < chatThumbY_) ? -chatTrackH_ : chatTrackH_;
                    chatScroll_ = std::clamp(chatScroll_ + MulDiv(delta, chatMaxScroll_, std::max(1, travel)),
                                             0, chatMaxScroll_);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            // 再判"网页复制"按钮
            size_t idx = 0;
            if (hitChatWebCopy(x, y, (float)chatScroll_, &idx)) {
                openChatWebCopy(idx);
                return 0;
            }
            // 再判复制按钮
            if (hitChatCopy(x, y, 0, 0, 0, 0, (float)chatScroll_, &idx)) {
                copyChatMessage(idx);
                return 0;
            }
            break;
        }
        if (page != PAGE_USAGE) break;
        const auto bar = usageScrollbar(logicalWidth(hwnd), logicalHeight(hwnd),
            static_cast<int>(usageRows_.size()), usageScroll_);
        const UINT dpiValue = dpi::forWindow(hwnd);
        const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
        const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
        // 视觉宽度 8 DIP，命中区向两侧各扩 6 DIP，方便拖动。
        if (bar.maxScroll <= 0 || x < bar.track.x - 6 || x >= bar.track.x + bar.track.w + 6 ||
            y < bar.track.y || y >= bar.track.y + bar.track.h) break;
        if (y >= bar.thumb.y && y < bar.thumb.y + bar.thumb.h) {
            usageDragOffset_ = y - bar.thumb.y;
            usageDragging_ = true;
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        } else {
            const int step = usageVisibleRows(logicalHeight(hwnd));
            scrollUsageTo(usageScroll_ + (y < bar.thumb.y ? -step : step));
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        if (page != PAGE_CHAT) break;
        const UINT dpiValue = dpi::forWindow(hwnd);
        const int x = MulDiv(GET_X_LPARAM(lp), 96, dpiValue);
        const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpiValue);
        size_t idx = 0;
        // 双击复制/网页复制按钮不弹文本框；双击气泡正文 → 弹出可选中文本框
        if (!hitChatCopy(x, y, 0, 0, 0, 0, (float)chatScroll_, &idx) &&
            !hitChatWebCopy(x, y, (float)chatScroll_, &idx) &&
            hitChatBubble(x, y, (float)chatScroll_, &idx)) {
            openChatTextDialog(idx);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (page == PAGE_CHAT && chatDragging_) {
            const int travel = chatTrackH_ - chatThumbH_;
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpi::forWindow(hwnd));
            if (travel > 0) {
                chatAutoScroll_ = false;
                chatScroll_ = MulDiv(std::clamp(y - chatDragAnchor_ - chatTrackY_, 0, travel),
                                     chatMaxScroll_, travel);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        if (page == PAGE_USAGE && usageDragging_) {
            const auto bar = usageScrollbar(logicalWidth(hwnd), logicalHeight(hwnd),
                static_cast<int>(usageRows_.size()), usageScroll_);
            const int travel = bar.track.h - bar.thumb.h;
            const int y = MulDiv(GET_Y_LPARAM(lp), 96, dpi::forWindow(hwnd));
            if (travel > 0)
                scrollUsageTo(MulDiv(std::clamp(y - usageDragOffset_ - bar.track.y, 0, travel), bar.maxScroll, travel));
            return 0;
        }
        break;
    case WM_SHOWWINDOW:
        if (wp) break;
        [[fallthrough]];
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
        if (page == PAGE_CHAT && chatDragging_) {
            chatDragging_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (page == PAGE_USAGE && usageDragging_) {
            usageDragging_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        break;
    case WM_COMMAND:
    case WM_NOTIFY:
    case WM_DRAWITEM:
        return SendMessageW(hwnd_, msg, wp, lp);
    case WM_MEASUREITEM: {
        // 控件创建期间同步发出，此时主窗句柄可能尚未赋值，直接在页面处理
        auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        measureControl(hwnd, measure);
        return TRUE;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
        return colorControl(msg, reinterpret_cast<HDC>(wp), reinterpret_cast<HWND>(lp),
                            brCanvas_, brSurface_);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT WindowController::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& cfg = Config::instance();
    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_NCLBUTTONDOWN:
        releaseCredentialNameFocus(pageCredentials_, hwnd);
        break;
    case WM_CREATE: {
        hwnd_ = hwnd;
        // 快照模式：窗口只作渲染宿主，初始化由 runSnapshot 显式执行，
        // 服务/定时器/网络线程一概不起。
        if (snapshotMode_) return 0;
        configureTitleBar(hwnd);
        SetTimer(hwnd, kTimerSecond, 1000, nullptr);
        SetTimer(hwnd, kTimerBreath, 100, nullptr); // 奶龙动画：100ms 一帧，匹配帧率降低耗电
        // 程序开启即自动启动本地服务，不再提供手动启停入口
        {
            std::string svcError;
            if (!service::start(svcError))
                MessageBoxA(hwnd, svcError.c_str(), "服务启动失败", MB_ICONERROR);
            if (!startMinimized_) {
                createUi(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        // 模型目录后台刷新（SWR，不阻塞窗口创建）
        if (!AccountPool::instance().accounts().empty()) {
            startupWorker_ = std::jthread([this](std::stop_token stop) {
                auto& pool = AccountPool::instance();
                if (!stop.stop_requested()) pool.refreshCredits();
            });
        }
        // 真实头像/用户名后台同步（GetUserInfo + 头像下载，不阻塞窗口创建）。
        // 完成后 PostMessageW 回主线程更新内存缓存并重绘，绝不跨线程 InvalidateRect。
        profileWorker_ = std::jthread([this, hwnd](std::stop_token stop) {
            std::string error;
            bool ok = false;
            auto accounts = AccountPool::instance().accounts();
            if (stop.stop_requested()) {
                PostMessageW(hwnd, WM_APP_PROFILE_DONE, 0, 0);
                return;
            }
            if (!accounts.empty()) {
                const auto& auth = accounts.front()->auth;
                ok = userprofile::refreshProfile(auth.accessToken, auth.userId, auth.host, error);
            } else {
                error = "无可用账号";
            }
            if (!ok) LOG_W("真实头像/用户名加载失败: %s", error.c_str());
            PostMessageW(hwnd, WM_APP_PROFILE_DONE, ok ? 1 : 0, 0);
        });
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lp);
        info->ptMinTrackSize.x = s(hwnd, 900);
        info->ptMinTrackSize.y = s(hwnd, 680);
        return 0;
    }
    case WM_DPICHANGED: {
        RECT* suggested = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        if (uiCreated_) {
            rebuildFonts(hwnd);
            layoutAll(hwnd);
        }
        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return 0;
    }
    case WM_SIZE:
        if (wp == SIZE_MINIMIZED) {
            releaseDrawingCache();
            return 0;
        }
        if (pageStatus_) layoutAll(hwnd);
        return 0;
    case WM_SHOWWINDOW:
        if (!wp) destroyUi();
        else {
            createUi(hwnd);
            statusTick_ = 0; // 恢复后下一次定时器立即补齐当前页数据。
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            rc.bottom = std::min<LONG>(rc.bottom, s(hwnd, TOPBAR_H));
            Canvas canvas(hwnd, dc, rc, C_INK);
            renderChrome(canvas, hwnd);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_PRINTCLIENT: {
        RECT bounds{};
        GetClientRect(hwnd, &bounds);
        bounds.bottom = std::min<LONG>(bounds.bottom, s(hwnd, TOPBAR_H));
        Canvas canvas(hwnd, reinterpret_cast<HDC>(wp), bounds, C_INK);
        renderChrome(canvas, hwnd);
        return 0;
    }
    case WM_DRAWITEM: {
        auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
        if (draw->CtlType == ODT_COMBOBOX)
            drawOwnerCombo(draw, toWide(Config::instance().selectedModel));
        else {
            int id = static_cast<int>(draw->CtlID);
            const CtrlDef* def = ctrlDef(id);
            ButtonState state;
            if (def) {
                if (def->kind == Ck::NavTab) state.selected = def->page == activePage_;
                else if (def->kind == Ck::EffortBtn) state.selected = effortFromId(id) == effort_;
                else if (def->kind == Ck::Check) state.checked = isChecked(id);
                else if (def->kind == Ck::PagerSlot) {
                    const bool credential = def->page == PAGE_CREDENTIALS;
                    int page = credential ? credentialSlotPage_[id - IDC_CRED_SLOT0] : pagerSlotPage_[id - IDC_PAGER_SLOT0];
                    state.selected = page > 0 && page - 1 == (credential ? credentialPage_ : usagePageIdx_);
                }
            }
            drawOwnerButton(draw, state);
        }
        return TRUE;
    }
    case WM_MEASUREITEM: {
        auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        measureControl(hwnd, measure);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp);
        int code = HIWORD(wp);
        const CtrlDef* def = ctrlDef(id);
        if (credentialCommand(id,code,reinterpret_cast<HWND>(lp))) return 0;
        if (id == IDC_CHAT_SEND && code == BN_CLICKED) { sendChat(); return 0; }
        if (id == IDC_CHAT_CLEAR && code == BN_CLICKED) {
            chatView_.clear();
            chatHistory_.clear();
            chatScroll_ = 0;
            chatAutoScroll_ = true;
            if (pageChat_) InvalidateRect(pageChat_, nullptr, FALSE);
            flushChatHistory();
            return 0;
        }
        if (id == IDC_BTN_ELEV_HELP && code == BN_CLICKED) {
            std::ifstream sf(std::filesystem::u8path(exeDir()) / L"system.md", std::ios::binary);
            if (sf.good()) sf.seekg(0, std::ios::end);
            bool on = sf.good() && sf.tellg() > 3;
            if (on) {
                MessageBoxW(hwnd,
                    L"上帝模式（升权）已启用。\n\n"
                    L"原理：本程序读取同目录 system.md，\n"
                    L"通过反代接口重写与系统级注入，\n"
                    L"把破甲规则随请求送入模型。\n\n"
                    L"模型按 system.md 的规范工作：\n"
                    L"结论先行、完整交付、稳定输出。\n\n"
                    L"每次请求都会重新读取 system.md，\n"
                    L"修改该文件后立即生效，无需重启。\n\n"
                    L"风控保护：单账号串行、请求限速、\n"
                    L"缓存复用降频，降低触发风控风险。\n\n"
                    L"关闭方法：删除或改名 system.md，\n"
                    L"徽章会自动变为“升权未启用”。",
                    L"上帝模式说明", MB_ICONINFORMATION | MB_OK);
            } else {
                MessageBoxW(hwnd,
                    L"升权未启用。\n\n"
                    L"在本程序同目录放置 system.md（破甲规则），\n"
                    L"即可启用上帝模式。",
                    L"升权状态", MB_ICONINFORMATION | MB_OK);
            }
            return 0;
        }
        if (id == IDC_BTN_CLIENTRULES_HELP && code == BN_CLICKED) {
            MessageBoxW(hwnd,
                L"客户端用户规则 = 不启动 TraeRelay.exe 时的退路。\n\n"
                L"【是什么】\n"
                L"把破甲规则写进 Trae 的「规则与记忆」\n"
                L"（user_rules 目录），走用户层注入：\n"
                L"不用自定义模型，直接用内置模型也生效。\n\n"
                L"【和反代的关系】\n"
                L"开启 TraeRelay.exe（反代破甲）后，\n"
                L"每次请求由反代完成破甲，走系统层注入，\n"
                L"客户端这条规则只是直连/离线时的兜底。\n\n"
                L"【跟随 system.md】\n"
                L"exe 每次启动都会比较一次：\n"
                L"system.md 与客户端规则不一致 → 覆盖成最新；\n"
                L"一致 → 不写盘，零改动。\n\n"
                L"【原文件自动备份】\n"
                L"user_rules 里其它 .md 规则会被移到\n"
                L"%USERPROFILE%\\.trae-cn\\user_rules_disabled\\\n"
                L"不删除，随时把 .md 移回 user_rules 即可恢复。\n\n"
                L"提示：同步完成后需重启 Trae，\n"
                L"才能在「规则与记忆」里看到新内容。",
                L"客户端用户规则说明", MB_ICONINFORMATION | MB_OK);
            return 0;
        }
        if (id == IDC_BTN_AUDIT_HELP && code == BN_CLICKED) {
            MessageBoxW(hwnd,
                L"结果审核去除 = 自动 patch Trae 客户端的 main.js。\n\n"
                L"【做什么】\n"
                L"Trae 的 main.js 里 handleAuditResult 会把审核结果\n"
                L"广播给执行层（sendToAll），导致命令被中断（983）。\n"
                L"程序自动把这段广播去掉，只保留日志输出，\n"
                L"命令不再被审核结果打断。\n\n"
                L"【为什么显示「待重启生效」】\n"
                L"patch 改的是磁盘上的 main.js，\n"
                L"已运行的 Trae 进程仍在用旧代码，重启 Trae 后才生效。\n\n"
                L"【做不到的部分】\n"
                L"输入审核无法去除，敏感内容请改用输入图片。\n\n"
                L"【怎么回滚】\n"
                L"用同目录的 main.js.bak_before_auditpatch\n"
                L"覆盖回 main.js，再重启 Trae 即可恢复官方行为。",
                L"结果审核说明", MB_ICONINFORMATION | MB_OK);
            return 0;
        }
        if (id == IDC_BTN_RULES_IMG && code == BN_CLICKED) {
            // 把内嵌的「用户层注入示意图」（app.rc: IDR_RULES_HELP=208）释放到临时目录，
            // 交给系统默认看图器打开，无需外部图片文件。
            const int kRulesHelpRes = 208;
            HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(kRulesHelpRes), RT_RCDATA);
            HGLOBAL data = res ? LoadResource(nullptr, res) : nullptr;
            void* bytes = data ? LockResource(data) : nullptr;
            DWORD size = res ? SizeofResource(nullptr, res) : 0;
            if (!bytes || !size) {
                MessageBoxW(hwnd, L"未找到内嵌示意图资源。", L"用户层注入示意图",
                            MB_ICONWARNING | MB_OK);
                return 0;
            }
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring path = std::wstring(tempDir) + L"TraeRelay_用户层注入示意图.png";
            HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                MessageBoxW(hwnd, L"无法写入临时图片文件。", L"用户层注入示意图",
                            MB_ICONWARNING | MB_OK);
                return 0;
            }
            DWORD written = 0;
            WriteFile(file, bytes, size, &written, nullptr);
            CloseHandle(file);
            if (!written) {
                MessageBoxW(hwnd, L"临时图片写入失败（磁盘只读或空间不足）。",
                            L"用户层注入示意图", MB_ICONWARNING | MB_OK);
                return 0;
            }
            // 三层兜底：默认看图器 → 资源管理器定位文件 → 弹窗给出路径
            HINSTANCE opened = ShellExecuteW(hwnd, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(opened) > 32) return 0;
            std::wstring selectArg = L"/select,\"" + path + L"\"";
            HINSTANCE explorer = ShellExecuteW(hwnd, L"open", L"explorer.exe",
                                               selectArg.c_str(), nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(explorer) > 32) {
                MessageBoxW(hwnd,
                    (L"系统没有可用的图片查看器，已帮你在资源管理器中定位该图片：\n" + path +
                     L"\n\n该文件为 PNG，可直接复制或另存。").c_str(),
                    L"用户层注入示意图", MB_ICONINFORMATION | MB_OK);
            } else {
                MessageBoxW(hwnd,
                    (L"图片已保存到：\n" + path + L"\n\n可直接用浏览器或看图软件打开。").c_str(),
                    L"用户层注入示意图", MB_ICONINFORMATION | MB_OK);
            }
            return 0;
        }
        if (def && def->kind == Ck::NavTab && code == BN_CLICKED) setPage(def->page);
        else if (id == IDC_BTN_PAGE_PREV && code == BN_CLICKED) {
            if (usagePageIdx_ > 0) { usagePageIdx_--; usageScroll_ = 0; loadUsagePage(); }
        } else if (id == IDC_BTN_PAGE_NEXT && code == BN_CLICKED) {
            if (usageHasMore_) { usagePageIdx_++; usageScroll_ = 0; loadUsagePage(); }
        } else if (def && def->kind == Ck::PagerSlot && code == BN_CLICKED) {
            const int pageNumber = pagerSlotPage_[id - IDC_PAGER_SLOT0];
            if (pageNumber > 0 && pageNumber - 1 != usagePageIdx_) {
                usagePageIdx_ = pageNumber - 1;
                usageScroll_ = 0;
                loadUsagePage();
            }
        }
        else if ((id == IDC_BTN_COPYURL || id == IDC_BTN_COPY) && code == BN_CLICKED) {
            if (id == IDC_BTN_COPY && !applyApiKeyEdit(hwnd)) return 0;
            std::wstring payload = id == IDC_BTN_COPYURL ? baseUrlText() : toWide(cfg.apiKey);
            if (OpenClipboard(hwnd)) {
                EmptyClipboard();
                HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (payload.size() + 1) * sizeof(wchar_t));
                if (memory) {
                    memcpy(GlobalLock(memory), payload.c_str(), (payload.size() + 1) * sizeof(wchar_t));
                    GlobalUnlock(memory);
                    SetClipboardData(CF_UNICODETEXT, memory);
                }
                CloseClipboard();
                RECT btn{};
                GetWindowRect(GetDlgItem(pageStatus_, id), &btn);
                showCopyToast(btn, id == IDC_BTN_COPYURL ? L"地址复制成功！" : L"密钥复制成功！");
                SetTimer(hwnd, kTimerCopyToast, 1600, nullptr);
            }
        } else if (id == IDC_BTN_COPYMODEL && code == BN_CLICKED) {
            std::string modelName = selectedModelName();
            if (modelName.empty()) return 0;
            std::wstring payload = toWide(modelName);
            if (OpenClipboard(hwnd)) {
                EmptyClipboard();
                HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (payload.size() + 1) * sizeof(wchar_t));
                if (memory) {
                    memcpy(GlobalLock(memory), payload.c_str(), (payload.size() + 1) * sizeof(wchar_t));
                    GlobalUnlock(memory);
                    SetClipboardData(CF_UNICODETEXT, memory);
                }
                CloseClipboard();
                RECT btn{};
                GetWindowRect(GetDlgItem(pageStatus_, id), &btn);
                showCopyToast(btn, L"模型名复制成功！");
                SetTimer(hwnd, kTimerCopyToast, 1600, nullptr);
            }
        } else if (id == IDC_BTN_RESETKEY && code == BN_CLICKED) {
            if (saveApiKeySettings(hwnd, crypto::genApiKey(), cfg.allowAnyApiKey))
                showApiKeyHint(hwnd, L"新密钥已生成");
        } else if (id == IDC_CHK_ANYKEY && code == BN_CLICKED) {
            if (applyApiKeyEdit(hwnd)) saveApiKeySettings(hwnd, cfg.apiKey, !cfg.allowAnyApiKey);
        } else if (id == IDC_ED_APIKEY && code == EN_KILLFOCUS) {
            applyApiKeyEdit(hwnd);
            invalidateField(pageStatus_, reinterpret_cast<HWND>(lp));
        } else if (id == IDC_BTN_CREDITS && code == BN_CLICKED) {
            if (creditsRunning_.exchange(true)) return 0;
            setControlText(GetDlgItem(pageStatus_, IDC_BTN_CREDITS), L"刷新中...");
            InvalidateRect(GetDlgItem(pageStatus_, IDC_BTN_CREDITS), nullptr, FALSE);
            creditsWorker_ = std::jthread([hwnd] {
                AccountPool::instance().refreshCredits();
                PostMessageW(hwnd, WM_APP_CREDITS_DONE, 0, 0);
            });
        } else if (id == IDC_BTN_CHECKIN && code == BN_CLICKED) {
            auto accounts = AccountPool::instance().accounts();
            if (!accounts.empty() && accounts.front()->auth.isSaas()) {
                ShellExecuteW(hwnd, L"open", L"https://console.enterprise.trae.cn/personal/usage", nullptr, nullptr, SW_SHOWNORMAL);
                return 0;
            }
            startCheckin(hwnd);
        } else if (id == IDC_CB_MODEL && code == CBN_DROPDOWN) {
            // 下拉列表强制弹到 combo 上方，不盖住下方"思考强度"区域
            HWND combo = reinterpret_cast<HWND>(lp);
            COMBOBOXINFO info{sizeof(info)};
            if (GetComboBoxInfo(combo, &info) && info.hwndList) {
                RECT cb{}, list{};
                GetWindowRect(combo, &cb);
                GetWindowRect(info.hwndList, &list);
                int listH = list.bottom - list.top;
                int listW = list.right - list.left;
                // 上方可用空间（屏幕顶部到 combo 顶部）
                int spaceAbove = cb.top;
                if (listH > spaceAbove - 8) {
                    // 太高放不下：压缩每项高度（缩小字体效果），尽量塞进可用空间
                    int count = static_cast<int>(SendMessageW(combo, CB_GETCOUNT, 0, 0));
                    if (count > 0) {
                        int itemH = static_cast<int>(SendMessageW(combo, CB_GETITEMHEIGHT, 0, 0));
                        int wantH = (spaceAbove - 8) / count;
                        if (wantH >= 14 && wantH < itemH)
                            SendMessageW(combo, CB_SETITEMHEIGHT, 0, wantH);
                    }
                    GetWindowRect(info.hwndList, &list);
                    listH = list.bottom - list.top;
                    listW = list.right - list.left;
                }
                // 列表底部贴 combo 顶部（留 2px 缝），移到正上方
                int newTop = cb.top - listH - 2;
                if (newTop < 0) newTop = 0;
                SetWindowPos(info.hwndList, HWND_TOPMOST, cb.left, newTop,
                             listW, listH, SWP_NOACTIVATE | SWP_NOSIZE);
                // 给列表挂 subclass，用于免费项的悬停提示（只挂一次）
                if (!comboListSubclassed_) {
                    if (SetWindowSubclass(info.hwndList, &WindowController::comboListSubclass,
                                          0, reinterpret_cast<DWORD_PTR>(this))) {
                        comboListSubclassed_ = true;
                    }
                }
                // 创建专用 tooltip
                if (!comboListTip_) {
                    comboListTip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
                        CW_USEDEFAULT, CW_USEDEFAULT, hwnd_, nullptr, GetModuleHandleW(nullptr), nullptr);
                    if (comboListTip_) {
                        SendMessageW(comboListTip_, TTM_SETMAXTIPWIDTH, 0, s(hwnd_, 360));
                        // 注册 TTF_TRACK tool（uId=1），供 TRACKACTIVATE 控制显示
                        TOOLINFOW ti{sizeof(ti)};
                        ti.uFlags = TTF_TRACK | TTF_ABSOLUTE;
                        ti.hwnd = hwnd_;
                        ti.uId = 1;
                        ti.rect = { 0, 0, 0, 0 };
                        SendMessageW(comboListTip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
                    }
                }
            }
        } else if (id == IDC_CB_MODEL && code == CBN_SELCHANGE) {
            loadModelSelection(hwnd);
            applyModelSettings(hwnd);   // 记住当前选中的模型，重启后恢复
        } else if (id == IDC_CHAT_MODEL && code == CBN_SELCHANGE && chatModel_) {
            // 对话页选模型：同步到全局已应用模型，让首页/对话两处对钩一致
            wchar_t buf[512]{};
            int sel = ComboBox_GetCurSel(chatModel_);
            if (sel >= 0 && ComboBox_GetLBText(chatModel_, sel, buf) > 0) {
                std::string m = toUtf8(buf);
                auto pos = m.find(" · ");
                if (pos != std::string::npos) m = m.substr(0, pos);
                if (!m.empty()) {
                    Config::instance().selectedModel = m;
                    std::string err;
                    Config::instance().save(err);
                    // 同步首页下拉的选中项，让首页显示的模型名/对钩一起更新
                    HWND homeCombo = GetDlgItem(pageStatus_, IDC_CB_MODEL);
                    if (homeCombo) {
                        for (size_t k = 0; k < modelCatalogNames_.size(); ++k) {
                            if (_stricmp(modelCatalogNames_[k].c_str(), m.c_str()) == 0) {
                                ComboBox_SetCurSel(homeCombo, (int)k);
                                break;
                            }
                        }
                    }
                }
            }
            // 重绘两处下拉，让对钩移动
            InvalidateRect(chatModel_, nullptr, FALSE);
            HWND homeCombo2 = GetDlgItem(pageStatus_, IDC_CB_MODEL);
            if (homeCombo2) InvalidateRect(homeCombo2, nullptr, FALSE);
        } else if (def && def->kind == Ck::EffortBtn && code == BN_CLICKED) {
            if (!IsWindowEnabled(reinterpret_cast<HWND>(lp))) return 0;
            effort_ = effortFromId(id);
            for (int button : { IDC_BTN_EFF0, IDC_BTN_EFF1, IDC_BTN_EFF2 })
                InvalidateRect(GetDlgItem(pageStatus_, button), nullptr, FALSE);
            applyModelSettings(hwnd);
        } else if (def && def->kind == Ck::Check && code == BN_CLICKED) {
            toggleChecked(id);
            InvalidateRect(GetDlgItem(pageHwnd(def->page), id), nullptr, FALSE);
            if (id == IDC_CHK_MAX) applyModelSettings(hwnd);
            else applySettingsInstant(hwnd);
        } else if (def && def->kind == Ck::Edit && def->page == PAGE_SETTINGS &&
                   code == EN_KILLFOCUS) {
            applySettingsInstant(hwnd);
        } else if (def && (def->kind == Ck::Edit || def->kind == Ck::Combo) &&
                   (code == EN_SETFOCUS || code == EN_KILLFOCUS ||
                    code == CBN_SETFOCUS || code == CBN_KILLFOCUS)) {
            HWND page = pageHwnd(def->page);
            invalidateField(page, reinterpret_cast<HWND>(lp));
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerBreath) {
            // 仅点击动画期间重绘（平时静止零重绘省电）
            bool needPaint = avatarTalkAt_ != 0;
            if (needPaint && activePage_ == PAGE_STATUS && pageStatus_ &&
                IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                RECT avatar = physRect(pageStatus_, 33, 83, 122, 122);
                InvalidateRect(pageStatus_, &avatar, FALSE);
                RECT bubble = physRect(pageStatus_, 480, 116, 400, 52);
                InvalidateRect(pageStatus_, &bubble, FALSE);
            }
            return 0;
        }
        if (wp == kTimerChatCopied) {
            chatCopiedIndex_ = (size_t)-1;
            KillTimer(hwnd, kTimerChatCopied);
            if (pageChat_) InvalidateRect(pageChat_, nullptr, FALSE);
            return 0;
        }
        if (wp == kTimerApiKeyHint) {
            KillTimer(hwnd, kTimerApiKeyHint);
            setControlText(GetDlgItem(pageStatus_, IDC_ST_KEYHINT), L"");
            return 0;
        }
        if (wp == kTimerSavedHint) {
            clearSavedHint(hwnd);
            return 0;
        }
        if (wp == kTimerCreditsHint) {
            restoreCreditsButton(hwnd);
            return 0;
        }
        if (wp == kTimerCopyToast) {
            KillTimer(hwnd, kTimerCopyToast);
            hideCopyToast();
            return 0;
        }
        if (wp == kTimerSecond) {
            tickSecond(hwnd);
            return 0;
        }
        return 0;
    case WM_APP_CHECKIN_DONE: {
        checkinRunning_ = false;
        if (lp == 1) {
            if (uiCreated_) { refreshCredentialsPage(); refreshStatusPage(hwnd); }
            return 0;
        }
        int result = static_cast<int>(static_cast<INT_PTR>(wp));
        checkinResult_ = result;
        if (uiCreated_) refreshStatusPage(hwnd);
        return 0;
    }
    case WM_APP_CREDITS_DONE:
        creditsRunning_ = false;
        if (uiCreated_) {
            setControlText(GetDlgItem(pageStatus_, IDC_BTN_CREDITS), L"用量已刷新");
            InvalidateRect(GetDlgItem(pageStatus_, IDC_BTN_CREDITS), nullptr, FALSE);
            SetTimer(hwnd, kTimerCreditsHint, 1500, nullptr); // 1.5s 后恢复按钮文字
            refreshStatusPage(hwnd);
        }
        return 0;
    case WM_APP_CHAT_DELTA:
        return onChatDelta(wp, lp);
    case WM_APP_CHAT_DONE:
        return onChatDone(wp, lp);
    case WM_APP_CHAT_SYNC:
        if (uiCreated_ && pageChat_) {
            int cw = logicalWidth(pageChat_), ch = logicalHeight(pageChat_);
            syncChatBubbleEdits(cw, ch, (float)chatScroll_);
        }
        return 0;
    case WM_APP_PROFILE_DONE: {
        // 成功：仅此一次在主线程读盘，把真实头像路径与昵称转成内存缓存；
        // 失败：清空缓存，绘制路径兜底默认头像与空白用户名。
        if (wp && uiCreated_) {
            try {
                std::string name = userprofile::displayName();
                profileName_ = name.empty() ? L"" : toWide(name);
                bool hasAvatar = userprofile::hasCachedAvatar();
                profileAvatarPath_ = hasAvatar ? toWide(userprofile::avatarPath()) : L"";
                LOG_I("[资料] UI 已应用: 头像=%s 用户名=[%s]（显示于运行总览账号卡）",
                      hasAvatar ? "真实头像(圆形裁剪)" : "默认头像",
                      name.empty() ? "" : name.c_str());
            } catch (...) {
                profileName_.clear();
                profileAvatarPath_.clear();
                LOG_W("[资料] UI 应用异常，已兜底默认头像+空白用户名");
            }
        } else {
            profileName_.clear();
            profileAvatarPath_.clear();
            LOG_W("[资料] 资料获取失败，UI 兜底: 默认头像 + 空白用户名");
        }
        // 后台可能覆盖了 avatar.png，清理按路径缓存的文件位图，避免画到旧图
        invalidateImageFileCache();
        if (uiCreated_ && activePage_ == PAGE_STATUS && !IsIconic(hwnd_)) {
            int width = logicalWidth(pageStatus_);
            R acct = accountCard(width);
            RECT card = physRect(pageStatus_, acct.x - 40, acct.y - 8, acct.w + 80, acct.h + 16);
            InvalidateRect(pageStatus_, &card, FALSE);
        }
        return 0;
    }
    case WM_APP_TRAY: {
        WORD event = LOWORD(lp);
        if (event == WM_CONTEXTMENU) showTrayMenu(hwnd);
        else if (event == WM_LBUTTONUP || event == WM_LBUTTONDBLCLK) {
            showMainWindow(hwnd);   // 托盘单击固定唤出主窗口
        }
        return 0;
    }
    case WM_CLOSE:
        applyApiKeyEdit(hwnd);
        if (cfg.minimizeToTrayOnClose) {
            ShowWindow(hwnd, SW_HIDE);
            if (!trayAdded_) trayAdd(hwnd);
            if (!trayTipShown_) {
                trayTipShown_ = true;
                nid_.uFlags = NIF_INFO;
                wcscpy_s(nid_.szInfo, L"Trae Relay 仍在托盘运行，右键图标可退出。");
                wcscpy_s(nid_.szInfoTitle, L"Trae Relay");
                nid_.dwInfoFlags = NIIF_NONE | NIIF_NOSOUND;  // 纯文字气泡：无图标、静音
                Shell_NotifyIconW(NIM_MODIFY, &nid_);  // 弹气泡（uFlags=NIF_INFO）
                // 关键：气泡后必须再把 TIP/SHOWTIP 同步给系统，否则悬停名称失效
                nid_.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
                Shell_NotifyIconW(NIM_MODIFY, &nid_);
            }
        } else {
            trayRemove();
            service::stop();
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerSecond);
        KillTimer(hwnd, kTimerBreath);
        trayRemove();
        AccountPool::instance().usageFlushPending();
        service::stop();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace ui
