// 奶龙常驻动画：DirectComposition 绑定到现有窗口，动画由 DWM 合成线程驱动
// 进程主线程零唤醒、零重绘，电源占用极低
#include "ui/DragonDComp.h"
#include <dcomp.h>
#include <wincodec.h>
#include <d2d1.h>



namespace ui::dragon_dcomp {

struct Anim {
    IDCompositionDevice2* dev = nullptr;
    IDCompositionDesktopDevice* desktop = nullptr;
    IDCompositionTarget* target = nullptr;
    IDCompositionVisual* root = nullptr;
    IDCompositionVisual* sprite = nullptr;
    IDCompositionAnimation* anim = nullptr;
    IDCompositionSurface* surf = nullptr;
    RECT bounds{};
    float scale = 1.f;
    bool visible = true;
};

namespace {
const int kFrames = 20;
const double kStepMs = 100.0;

HRESULT loadSurface(Anim* a, int resId, UINT* ow, UINT* oh) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HRSRC hrsrc = FindResourceW(inst, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hrsrc) return E_FAIL;
    HGLOBAL hmem = LoadResource(inst, hrsrc);
    if (!hmem) return E_FAIL;
    void* data = LockResource(hmem);
    DWORD size = SizeofResource(inst, hrsrc);
    if (!data || !size) return E_FAIL;

    IWICImagingFactory* wic = nullptr;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                     IID_IWICImagingFactory, (void**)&wic);
    IWICStream* stream = nullptr;
    wic->CreateStream(&stream);
    stream->InitializeFromMemory(static_cast<BYTE*>(data), size);
    IWICBitmapDecoder* dec = nullptr;
    wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &dec);
    IWICBitmapFrameDecode* frame = nullptr;
    dec->GetFrame(0, &frame);
    frame->GetSize(ow, oh);
    IWICFormatConverter* conv = nullptr;
    wic->CreateFormatConverter(&conv);
    conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                     nullptr, 0.f, WICBitmapPaletteTypeCustom);

    ID2D1Factory* d2d = nullptr;
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d);
    a->dev->CreateSurface(*ow, *oh, DXGI_FORMAT_B8G8R8A8_UNORM,
                          DXGI_ALPHA_MODE_PREMULTIPLIED, &a->surf);
    ID2D1RenderTarget* rt = nullptr;
    RECT upd{ 0, 0, (LONG)*ow, (LONG)*oh };
    POINT off{};
    a->surf->BeginDraw(&upd, IID_PPV_ARGS(&rt), &off);
    ID2D1Bitmap* bmp = nullptr;
    rt->CreateBitmapFromWicBitmap(conv, &bmp);
    rt->BeginDraw();
    rt->DrawBitmap(bmp, D2D1::RectF(0, 0, (float)*ow, (float)*oh));
    rt->EndDraw();
    a->surf->EndDraw();
    bmp->Release(); rt->Release(); d2d->Release();
    conv->Release(); frame->Release(); dec->Release(); stream->Release(); wic->Release();
    return S_OK;
}

// 动画：translateX 从 bounds.left 起步，滚动 20 帧后 AddRepeat 无限循环
void buildAnim(Anim* a) {
    if (a->anim) { a->anim->Release(); a->anim = nullptr; }
    a->dev->CreateAnimation(&a->anim);
    float base = (float)a->bounds.left;
    float step = 110.f * a->scale; // 每帧物理步进
    a->anim->AddCubic(0, base, 0.f, 0.f, 0.f);
    for (int f = 1; f < kFrames; ++f)
        a->anim->AddCubic(f * kStepMs, base - (float)f * step, 0.f, 0.f, 0.f);
    double loop = kFrames * kStepMs;
    a->anim->AddCubic(loop, base - (float)(kFrames - 1) * step, 0.f, 0.f, 0.f);
    a->anim->AddRepeat(loop, loop);
    a->sprite->SetOffsetX(a->anim);
}
} // namespace

Anim* create(HWND host, RECT bounds, int resId) {
    auto* a = new Anim();
    a->bounds = bounds;
    int bw = bounds.right - bounds.left;
    a->scale = (float)bw / 110.f;

    // 用 CreateDevice2 直接拿 IDCompositionDesktopDevice（老接口 QI 到 desktop 会 E_NOINTERFACE）
    HRESULT h2 = DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(&a->desktop));
    if (FAILED(h2)) { destroy(a); return nullptr; }
    a->desktop->QueryInterface(IID_PPV_ARGS(&a->dev)); // Device2 接口用于 CreateSurface/Animation
    HRESULT h3 = a->desktop->CreateTargetForHwnd(host, TRUE, &a->target);
    if (FAILED(h3)) { destroy(a); return nullptr; }
    IDCompositionVisual2* root2 = nullptr;
    a->dev->CreateVisual(&root2);
    a->root = root2;
    a->target->SetRoot(a->root);

    UINT sw = 0, sh = 0;
    if (FAILED(loadSurface(a, resId, &sw, &sh))) { destroy(a); return nullptr; }

    IDCompositionVisual2* sprite2 = nullptr;
    a->dev->CreateVisual(&sprite2);
    a->sprite = sprite2;
    a->sprite->SetContent(a->surf);
    // 缩放：110 逻辑帧铺到物理 bounds 宽
    a->sprite->SetTransform(D2D1::Matrix3x2F::Scale(a->scale, a->scale));
    a->sprite->SetOffsetY((float)bounds.top);

    IDCompositionRectangleClip* clip = nullptr;
    a->dev->CreateRectangleClip(&clip);
    clip->SetLeft((float)bounds.left); clip->SetTop((float)bounds.top);
    clip->SetRight((float)bounds.right); clip->SetBottom((float)bounds.bottom);
    a->root->SetClip(clip);
    clip->Release();

    a->root->AddVisual(a->sprite, FALSE, nullptr);
    buildAnim(a);
    a->dev->Commit();
    return a;
}

void move(Anim* a, RECT bounds) {
    if (!a) return;
    a->bounds = bounds;
    a->scale = (float)(bounds.right - bounds.left) / 110.f;
    a->sprite->SetTransform(D2D1::Matrix3x2F::Scale(a->scale, a->scale));
    a->sprite->SetOffsetY((float)bounds.top);
    IDCompositionRectangleClip* clip = nullptr;
    a->dev->CreateRectangleClip(&clip);
    clip->SetLeft((float)bounds.left); clip->SetTop((float)bounds.top);
    clip->SetRight((float)bounds.right); clip->SetBottom((float)bounds.bottom);
    a->root->SetClip(clip);
    clip->Release();
    buildAnim(a);
    a->dev->Commit();
}

void show(Anim* a, bool visible) {
    if (!a || a->visible == visible) return;
    a->visible = visible;
    a->target->SetRoot(visible ? a->root : nullptr);
    a->dev->Commit();
}

void destroy(Anim* a) {
    if (!a) return;
    if (a->target) a->target->SetRoot(nullptr);
    if (a->anim) a->anim->Release();
    if (a->sprite) a->sprite->Release();
    if (a->root) a->root->Release();
    if (a->target) a->target->Release();
    if (a->surf) a->surf->Release();
    if (a->desktop) a->desktop->Release();
    if (a->dev) a->dev->Release();
    delete a;
}

} // namespace ui::dragon_dcomp
