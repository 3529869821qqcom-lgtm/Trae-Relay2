#pragma once
#include "ui/UiControls.h"
#include "accounts/AccountPool.h"
#include "accounts/Credentials.h"
#include "upstream/ModelCatalog.h"
#include <atomic>
#include <map>
#include <shellapi.h>
#include <thread>

namespace ui {
// 当前是否需要重启 Trae 才让结果审核 patch 生效（供定时器轮询）
bool auditNeedRestart();
class WindowController final {
public:
    WindowController();
    ~WindowController();
    WindowController(const WindowController&) = delete;
    WindowController& operator=(const WindowController&) = delete;
    int runGui(bool startMinimized);
    int runSnapshot(const std::string& dirUtf8);
    struct ChatBubble { std::string role, content; std::string model, time; }; // time/model 仅 assistant 用

private:
    static constexpr int TOPBAR_H = 64;
    static constexpr int kPageControlBase = 2000;
    static constexpr int IDI_APPICON = 101;
    static constexpr UINT WM_APP_TRAY = WM_APP + 1;
    static constexpr UINT WM_APP_CHECKIN_DONE = WM_APP + 2;
    static constexpr UINT WM_APP_CREDITS_DONE = WM_APP + 3;
    static constexpr UINT WM_APP_CHAT_DELTA = WM_APP + 4;   // 流式增量追加到消息框
    static constexpr UINT WM_APP_CHAT_DONE = WM_APP + 5;    // 一轮回复结束
    static constexpr UINT WM_APP_CHAT_SYNC = WM_APP + 6;    // 异步同步气泡EDIT（避免绘制期串绘）
    static constexpr UINT WM_APP_PROFILE_DONE = WM_APP + 7; // 后台真实头像/用户名同步完成
    enum Timers { kTimerSecond = 1, kTimerSavedHint, kTimerCreditsHint = 4, kTimerApiKeyHint, kTimerChatCopied = 5, kTimerBreath = 6, kTimerDonateCopy = 7, kTimerStatusCopy = 8, kTimerCopyToast = 9 };
    static LRESULT CALLBACK copyToastProc(HWND, UINT, WPARAM, LPARAM);
    void showCopyToast(const RECT& anchorScreen, const std::wstring& text);
    void hideCopyToast();
    HWND copyToast_ = nullptr;
    std::wstring copyToastText_;
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK pageProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    bool snapshotMode_ = false;
    bool startMinimized_ = false;
    bool uiCreated_ = false;
    
    HWND hwnd_ = nullptr;
    HWND pageStatus_ = nullptr;
    HWND pageSettings_ = nullptr;
    HWND pageUsage_ = nullptr;
    HWND pageCredentials_ = nullptr, navCredentials_ = nullptr;
    HWND pageAbout_ = nullptr, navAbout_ = nullptr;
    HWND pageDonate_ = nullptr, navDonate_ = nullptr;
    HWND pageChat_ = nullptr, navChat_ = nullptr;
    HWND chatInput_ = nullptr, chatSend_ = nullptr, chatClear_ = nullptr, chatModel_ = nullptr;
    std::atomic<bool> chatBusy_{false};
    std::jthread chatWorker_;
    std::vector<std::pair<std::string,std::string>> chatHistory_; // (role, content) 待落盘缓冲
    // 气泡视图：主线程维护的完整消息列表（role=username/assistant，content）
    std::vector<ChatBubble> chatView_;
    std::vector<HWND> chatBubbleEdits_; // 与 chatView_ 对应的只读 EDIT（可选中/双击/复制）
    int chatScroll_ = 0;          // 消息区向下滚动的像素（0=在底部/最新）
    int chatDragAnchor_ = -1;     // 拖动滚动条起点
    bool chatAutoScroll_ = true;  // 是否跟随最新消息
    bool chatDragging_ = false;   // 是否正在拖动滚动条
    DWORD chatLastPaint_ = 0;     // 流式重绘节流时间戳
    size_t chatCopiedIndex_ = (size_t)-1; // 最近复制的消息索引（显示"已复制"提示）
    DWORD chatCopiedAt_ = 0;
    int chatMaxScroll_ = 0;       // 当前最大滚动量（paint 时更新，供命中计算）
    int chatTrackX_ = 0, chatTrackY_ = 0, chatTrackW_ = 0, chatTrackH_ = 0; // 滚动条轨道
    int chatThumbY_ = 0, chatThumbH_ = 0;                                   // 滑块
    int credentialPage_ = 0;
    int credentialPagerX_ = 0, credentialSlotPage_[7] = {};
    std::vector<CredentialRow> credentialRows_;
    std::string credentialMessage_;
    std::atomic<bool> credentialWorking_{false};
    std::jthread credentialWorker_;
    void createCredentialsControls();
    void layoutCredentialsPage();
    void paintCredentialsPage(visual::Canvas& dc,int width,int height);
    void refreshCredentialsPage();
    bool credentialCommand(int id,int code,HWND control);
    HWND navStatus_ = nullptr;
    HWND navSettings_ = nullptr;
    HWND navUsage_ = nullptr;
    HWND endpointTooltips_ = nullptr;
    HWND comboListTip_ = nullptr;          // 下拉列表项的免费提示 tooltip
    bool comboListSubclassed_ = false;
    static LRESULT CALLBACK comboListSubclass(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
    int activePage_ = visual::PAGE_STATUS;
    // 真实头像/用户名（主线程内存缓存；后台线程同步后经 WM_APP_PROFILE_DONE 更新）。
    // 绘制路径只读这两个字符串，零磁盘 IO、零网络；为空时兜底默认头像与空白用户名。
    std::wstring profileAvatarPath_; // UTF-8 头像路径转宽，空=用内嵌默认头像
    std::wstring profileName_;       // 真实昵称，空=不显示用户名
    // 头像点击打字动画：点击后逐字浮现一句话，停留后淡出
    ULONGLONG avatarTalkAt_ = 0;   // 点击时间戳（GetTickCount64），0=无动画
    int avatarTalkIndex_ = 0;      // 当前台词索引
    std::vector<int> avatarTalkBag_; // 洗牌袋：100句打乱，走完一轮再重洗
    // 使用记录分页状态（每页 20 条，最多保留最近 100 条）
    int usagePageIdx_ = 0;
    bool usageHasMore_ = false;
    int usageScroll_ = 0; // 滚轮与右侧滑块共用页内位置，0 = 最新一条在顶
    bool usageDragging_ = false;
    int usageDragOffset_ = 0;
    bool usageEmpty_ = false;
    int usageTotalPages_ = 1;
    int pagerSlotPage_[7] = { 0 }; // 各页码槽对应页（0=空槽）；1-based
    int pagerX_ = 0;               // 分页条左缘（逻辑坐标），信息文字贴其左侧
    std::vector<UsageRecord> usageRows_; // 当前行数据（自绘列对齐用）
    // 思考强度三档状态（不再用控件 ID 充当状态值）
    enum Effort { EffortLow, EffortHigh, EffortXHigh };
    Effort effort_ = EffortHigh;
    // BS_OWNERDRAW 复选框的选中态必须自行维护（BM_SETCHECK 对非 checkbox 风格无效）
    std::map<int, bool> checkStates_;
    // 模型下拉按 index 对齐的真实 configName 与能力档案（下拉显示文本追加倍率）
    std::vector<std::string> modelCatalogNames_;
    std::vector<ModelCaps> modelCatalogCaps_;
    int catalogVersion_ = -1; // 已填充到 UI 的模型目录版本（ModelCatalog::version）
    
    unsigned int statusTick_ = 0;
    int lastAuditNeedRestart_ = -1; // 上次徽章的"需重启"状态（-1=未检测）
    
    
    HBRUSH brCanvas_ = nullptr;
    HBRUSH brSurface_ = nullptr;
    NOTIFYICONDATAW nid_{};
    bool trayAdded_ = false;
    bool trayTipShown_ = false;
    std::atomic<bool> checkinRunning_{ false };
    std::atomic<bool> creditsRunning_{ false };
    // 主线程维护，结果绑定发起签到时的账号和日期，避免刷新或切号串用。
    std::weak_ptr<Account> checkinAccount_;
    long long checkinDay_ = -1;
    int checkinResult_ = 2; // 2=未查询，1=已签到，0=领取成功，-1=失败
    
    struct UsagePagerLayout {
        HWND window = nullptr;
        int page = -1, pages = -1, width = -1, height = -1;
        UINT dpiValue = 0;
        bool empty = false, hasMore = false;
        bool operator==(const UsagePagerLayout&) const = default;
    };
    struct CardState {
        std::wstring nickname, credits;
        int state = -1;
        std::wstring creditsConsumed;
        long long tokens = 0;
        bool operator==(const CardState&) const = default;
    };
    UsagePagerLayout previousPager_;
    CardState previousCard_;
    HWND previousCardWindow_ = nullptr;
    std::jthread startupWorker_, creditsWorker_, checkinWorker_, profileWorker_;
    bool applyingSettings_ = false;
    bool applyingApiKey_ = false;
    HWND pageHwnd(int page);
    bool isChecked(int id);
    void setChecked(int id, bool value);
    void toggleChecked(int id);
    void rebuildFonts(HWND hwnd);
    void configureTitleBar(HWND hwnd);
    void registerClasses();
    LRESULT handlePageMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void renderPageContent(HDC target, HWND hwnd, int page);
    void paintPage(HWND hwnd, int page);
    void layoutAll(HWND hwnd);
    void createNavControls(HWND hwnd);
    void createPages(HWND hwnd);
    void createUi(HWND hwnd);
    void destroyUi();
    void setPage(int page);
    void paintStatusPage(visual::Canvas& dc, int width, int);
    void layoutStatusPage();
    std::wstring baseUrlText();
    void createStatusControls();
    void refreshStatusPage(HWND);
    bool applyApiKeyEdit(HWND hwnd);
    bool saveApiKeySettings(HWND hwnd, const std::string& key, bool allowAny);
    void showApiKeyHint(HWND hwnd, const std::wstring& text);
    const char* effortValue(Effort e);
    Effort effortFromId(int id);
    void paintModelSettings(visual::Canvas& dc, int width);
    void layoutModelSettings();
    void createModelControls();
    std::wstring modelRateLabel(const RateView& v);
    std::string selectedModelName();
    bool refreshModelSettings(HWND);
    void applyModelSettings(HWND hwnd);
    bool supportsEffort(const ModelCaps& caps, const std::string& effort);
    std::string nativeEffortFor(Effort effort, const ModelCaps& caps);
    void loadModelSelection(HWND);
    void paintSettingsPage(visual::Canvas& dc, int width, int);
    void paintAboutPage(visual::Canvas& dc, int width, int);
    void paintDonatePage(visual::Canvas& dc, int width, int);
    // 对话页（气泡式自绘）
    void paintChatPage(visual::Canvas& dc, int width, int height);
    void createChatControls();
    void layoutChatPage();
    void sendChat();
    void appendChatText(const std::string& text); // 追加到当前 assistant 气泡
    void flushChatHistory();
    void loadChatHistory();
    void scrollChat(int deltaLines);
    void syncChatBubbleEdits(int width, int height, float scrollTop); // 同步只读EDIT数量/文本/位置
    void destroyChatBubbleEdits();
    void copyChatMessage(size_t index);
    bool hitChatCopy(int px, int py, int ax, int ay, int aw, int ah, float scrollTop, size_t* outIndex);
    bool hitChatBubble(int px, int py, float scrollTop, size_t* outIndex); // 双击气泡命中
    bool hitChatWebCopy(int px, int py, float scrollTop, size_t* outIndex); // 网页复制按钮命中
    void openChatTextDialog(size_t index);
    void openChatWebCopy(size_t index);
    LRESULT onChatDelta(WPARAM wp, LPARAM lp);
    LRESULT onChatDone(WPARAM wp, LPARAM lp);
    void layoutSettingsPage();
    void createSettingsControls();
    void applySettingsInstant(HWND hwnd);
    void usagePagerItems(int cur, int total, int* slots);
    void layoutUsagePager(const UsagePagerLayout& layout);
    int layoutPager(const UsagePagerLayout& layout, int prevId, int nextId, int slotId, int* slotPages);
    void loadUsagePage(bool forcePaint = true);
    void scrollUsageTo(int position);
    void layoutUsagePage();
    void createUsageControls();
    void renderChrome(visual::Canvas& dc, HWND hwnd);
    void clearSavedHint(HWND hwnd);
    void restoreCreditsButton(HWND hwnd);
    static long long checkinLocalDay();
    void startCheckin(HWND hwnd);
    void tickAutoCheckin(HWND hwnd);
    void tickSecond(HWND hwnd);
    HICON appIcon();
    void trayAdd(HWND hwnd);
    void trayRemove();
    void showMainWindow(HWND hwnd);
    void showTrayMenu(HWND hwnd);
    const wchar_t* pageName(int page);
    void printChildControls(HWND page, HDC dc, int orgX, int orgY);
};
} // namespace ui
