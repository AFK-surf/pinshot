# PinShot — Microsoft Store submission

Store ID 9PG140MHXTBM · https://apps.microsoft.com/detail/9PG140MHXTBM · identity pengx17.PinShot / CN=0A62AE73-FF5C-4B40-9E2B-F24486072C86 (publisher pengx17) · PFN pengx17.PinShot_3t6r3b27cpzdr

Free · no ads · no in-app purchases · category Productivity › Utilities & tools · age rating via IARC

Capture, recording and OCR run locally. When the user asks for a translation, PinShot sends the recognized text to
the chosen provider. A language model may also receive the source app name and window title for context. Testing
the service sends a sample phrase. PinShot does not send the image or recording to the translation service.

The Microsoft Store handles updates for this build. Only direct downloads include the in-app updater, which
contacts the update service on request or when the user enables automatic checks.

## Capabilities (Partner Center › Submission options)

> **runFullTrust**
> PinShot is a desktop app (Win32, packaged with MSIX). It lives in the notification area, registers global shortcuts
> (Ctrl+Alt+A to take a screenshot, Ctrl+2 to pin the clipboard's image), shows a full-screen capture overlay and
> pinned images as always-on-top windows of its own, and reads and writes the clipboard. These are Win32 APIs that need
> a full-trust process.
>
> **graphicsCaptureProgrammatic**
> A Windows.Graphics.Capture session keeps the latest display frame in GPU memory so the capture shortcut can
> freeze the screen without opening a picker. The user chooses what to copy, save or pin. Scrolling capture stitches
> frames from a selected area. Recording starts only on request and can include system audio.
>
> **graphicsCaptureWithoutBorder**
> A persistent capture border would cover the edges of the display while PinShot waits for the next shortcut.
> Where borderless capture is unavailable, PinShot falls back to GDI for screenshots.

## English listing

**Product name:** PinShot

**Short description:**
Capture, mark up and pin screenshots, scroll through a long page or record part of your screen.

**Description:**
PinShot is a screenshot tool that gets out of your way.

Press Ctrl+Alt+A to freeze the screen. Hover to pick a window, or drag to pick any area; the
magnifier shows every pixel and its colour. Then mark it up and press Enter to copy it, Ctrl+S to save it, or Ctrl+T to
pin it on top of your other windows, where it stays while you work.

• Rectangles, ellipses, arrows and straight lines (hold Shift for horizontal, vertical or 45°), pen, numbered steps,
  text, mosaic and a focus tool that dims everything but what matters
• Select any mark to move it, reshape it, change its colour or thickness, or delete it; undo and redo
• Pins: drag to move, scroll to zoom, Ctrl+scroll to fade, right-click for copy, save, always on top and more; Ctrl+2
  pins the image on the clipboard
• Scroll up or down to capture a long page or conversation (Ctrl+L)
• Record a region with optional system audio (Ctrl+R), preview and trim it, then save or copy an MP4 or GIF
• Read and copy text from a capture or pin with offline OCR (Ctrl+O), or translate it in place
• HDR display support
• English and Chinese
• Free, no ads

Only requesting a translation or testing the translation service requires a connection. Translation sends text
to your chosen provider. Language models may also receive the app name and window title. The test uses a sample
phrase. The Microsoft Store handles updates. This build has no self-updater.

**Keywords:** screenshot, screen capture, snipping, pin, annotate, screen recording, OCR, scrolling screenshot

**What's new in this version:** Hardened screenshot, OCR, and scrolling-capture copy/save/pin flows to confirm success before closing; moved translation API keys into OS secret storage (Windows Credential Manager / macOS Keychain) and redacted error logs; fixed macOS standalone OCR bar transparency, BMP rotation alignment/sRGB, Windows recording write-failure recovery, atomic pin stack commits, and zero-layout dropdown animations.

## 中文商店介绍

**产品名：** PinShot

**简短描述：**
截图、标注、贴图，滚动截取长页面，或录下屏幕上的一块区域。

**描述：**
PinShot 是一个不打扰你的截图工具。

按下 Ctrl+Alt+A，屏幕随即定格。鼠标悬停自动选中窗口，拖动可以框选任意区域，放大镜显示每个像素和它的颜色。标注完按
Enter 复制、Ctrl+S 保存、Ctrl+T 贴图——贴图会一直浮在其他窗口上面，方便你边看边工作。

• 矩形、椭圆、箭头、直线（按住 Shift 水平、垂直或 45°）、画笔、序号、文字、马赛克，还有把重点之外都调暗的「聚焦」
• 选中任何标注都能移动、改形状、改颜色和粗细、删除；支持撤销和重做
• 贴图：拖动移动，滚轮缩放，Ctrl+滚轮调透明度，右键复制、保存、置顶等；Ctrl+2 把剪贴板里的图片直接贴出来
• 按 Ctrl+L 上下滚动，把长网页或聊天记录拼成一张图
• 按 Ctrl+R 录制选区，可同时录下系统声音。录完可预览、裁剪，再保存或复制为 MP4 或 GIF
• 按 Ctrl+O 离线识别截图或贴图里的文字，可直接选中复制，也可原地翻译
• 支持 HDR 显示器
• 中文、英文界面
• 免费、无广告

仅在你发起翻译或测试翻译服务时联网。翻译时会把识别出的文字发给你选择的服务，使用大模型时还可能附上来源应用名和窗口标题。测试时发送的是示例短句。商店版由 Microsoft Store 更新，不会自行检查或下载更新。

**关键词：** 截图、截屏、贴图、标注、长截图、录屏、文字识别

**新版本说明：** 加固截图、文字提取与长截图的复制/保存/贴图流程（确认成功后再关窗），翻译 API Key 迁入系统安全存储（Windows 凭据管理器 / macOS 钥匙串）并脱敏错误日志，修复 macOS 独立 OCR 浮条透明底与旋转对齐、Windows 录屏写失败止损、贴图历史防覆盖原子提交及下拉栏零重排动效。
