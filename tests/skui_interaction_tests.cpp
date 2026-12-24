#include "skui_runtime.h"
#include "skui_runtime_helpers.h"
#include "skui_dropdown.h"
#include "skui_virtual_table.h"
#ifdef _WIN32
#include "skui_win32_event_adapter.h"
#endif

#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkSurface.h"
#include "include/encode/SkJpegEncoder.h"
#include "include/encode/SkPngEncoder.h"
#include "include/encode/SkWebpEncoder.h"
#include "src/base/SkBase64.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#ifdef _WIN32
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr int kWidth = 140;
constexpr int kHeight = 90;

uint32_t pixelAt(const std::vector<uint32_t>& pixels, int x, int y) {
    return pixels[static_cast<size_t>(y) * kWidth + static_cast<size_t>(x)];
}

uint32_t pixelAt(const std::vector<uint32_t>& pixels, int width, int x, int y) {
    return pixels[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
}

constexpr uint32_t solidColor(unsigned r, unsigned g, unsigned b) {
    return 0xFF000000u | (r << 16u) | (g << 8u) | b;
}

std::string utf8PathText(const std::filesystem::path& path) {
#ifdef _WIN32
    const std::wstring wide = path.wstring();
    if (wide.empty()) {
        return {};
    }
    const int utf8Size = WideCharToMultiByte(CP_UTF8,
                                             0,
                                             wide.data(),
                                             static_cast<int>(wide.size()),
                                             nullptr,
                                             0,
                                             nullptr,
                                             nullptr);
    if (utf8Size <= 0) {
        return path.string();
    }
    std::string utf8(static_cast<size_t>(utf8Size), '\0');
    WideCharToMultiByte(CP_UTF8,
                        0,
                        wide.data(),
                        static_cast<int>(wide.size()),
                        utf8.data(),
                        utf8Size,
                        nullptr,
                        nullptr);
    return utf8;
#else
    const auto value = path.u8string();
    return std::string(value.begin(), value.end());
#endif
}

bool isMostlyRed(uint32_t color) {
    const unsigned red = (color >> 16u) & 0xFFu;
    const unsigned green = (color >> 8u) & 0xFFu;
    const unsigned blue = color & 0xFFu;
    return red > 180u && green < 80u && blue < 80u;
}

bool isMostlyBlue(uint32_t color) {
    const unsigned red = (color >> 16u) & 0xFFu;
    const unsigned green = (color >> 8u) & 0xFFu;
    const unsigned blue = color & 0xFFu;
    return blue > 180u && red < 80u && green < 80u;
}

bool isMostlyGreen(uint32_t color) {
    const unsigned red = (color >> 16u) & 0xFFu;
    const unsigned green = (color >> 8u) & 0xFFu;
    const unsigned blue = color & 0xFFu;
    return green > 180u && red < 80u && blue < 80u;
}

bool isDimBlue(uint32_t color) {
    const unsigned red = (color >> 16u) & 0xFFu;
    const unsigned green = (color >> 8u) & 0xFFu;
    const unsigned blue = color & 0xFFu;
    return blue >= 35u && blue <= 90u && red < 30u && green < 50u;
}

bool renderPixel(skui::Runtime& runtime, int x, int y, uint32_t& out) {
    std::vector<uint32_t> pixels;
    pixels.assign(static_cast<size_t>(kWidth) * kHeight, 0);
    if (!runtime.renderToBgraPixels(pixels.data(), kWidth, kHeight, static_cast<size_t>(kWidth) * sizeof(uint32_t), 1.0f)) {
        std::cerr << "render failed: " << runtime.lastError() << "\n";
        return false;
    }
    out = pixelAt(pixels, x, y);
    return true;
}

bool renderPixelWithColorSpace(skui::Runtime& runtime,
                               int x,
                               int y,
                               const sk_sp<SkColorSpace>& colorSpace,
                               uint32_t& out) {
    std::vector<uint32_t> pixels;
    pixels.assign(static_cast<size_t>(kWidth) * kHeight, 0);
    const SkImageInfo info = SkImageInfo::Make(kWidth,
                                               kHeight,
                                               kBGRA_8888_SkColorType,
                                               kPremul_SkAlphaType,
                                               colorSpace);
    const sk_sp<SkSurface> surface = SkSurfaces::WrapPixels(
        info,
        pixels.data(),
        static_cast<size_t>(kWidth) * sizeof(uint32_t));
    if (!surface) {
        std::cerr << "linear render surface creation failed\n";
        return false;
    }

    runtime.render(*surface->getCanvas());
    out = pixelAt(pixels, x, y);
    return true;
}

bool renderLinearPixel(skui::Runtime& runtime, int x, int y, uint32_t& out) {
    return renderPixelWithColorSpace(runtime, x, y, SkColorSpace::MakeSRGBLinear(), out);
}

bool renderSrgbPixel(skui::Runtime& runtime, int x, int y, uint32_t& out) {
    return renderPixelWithColorSpace(runtime, x, y, SkColorSpace::MakeSRGB(), out);
}

bool renderPixelAt(skui::Runtime& runtime, int width, int height, int x, int y, uint32_t& out) {
    std::vector<uint32_t> pixels;
    pixels.assign(static_cast<size_t>(width) * static_cast<size_t>(height), 0);
    if (!runtime.renderToBgraPixels(pixels.data(), width, height, static_cast<size_t>(width) * sizeof(uint32_t), 1.0f)) {
        std::cerr << "render failed: " << runtime.lastError() << "\n";
        return false;
    }
    out = pixelAt(pixels, width, x, y);
    return true;
}

bool renderPixels(skui::Runtime& runtime, std::vector<uint32_t>& pixels) {
    pixels.assign(static_cast<size_t>(kWidth) * kHeight, 0);
    if (!runtime.renderToBgraPixels(pixels.data(), kWidth, kHeight, static_cast<size_t>(kWidth) * sizeof(uint32_t), 1.0f)) {
        std::cerr << "render failed: " << runtime.lastError() << "\n";
        return false;
    }
    return true;
}

void waitForDirty(skui::Runtime& runtime) {
    for (int i = 0; i < 100 && !runtime.dirty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

bool renderAfterScroll(skui::Runtime& runtime) {
    uint32_t unused = 0;
    return renderPixel(runtime, 0, 0, unused);
}

bool isBrightPixel(uint32_t color) {
    return ((color >> 16u) & 0xffu) > 180u &&
           ((color >> 8u) & 0xffu) > 180u &&
           (color & 0xffu) > 180u;
}

int countBrightPixels(const std::vector<uint32_t>& pixels, int left, int top, int right, int bottom) {
    int count = 0;
    for (int y = std::max(0, top); y < std::min(kHeight, bottom); ++y) {
        for (int x = std::max(0, left); x < std::min(kWidth, right); ++x) {
            if (isBrightPixel(pixelAt(pixels, x, y))) {
                ++count;
            }
        }
    }
    return count;
}

bool isChromaticPixel(uint32_t color) {
    const int red = static_cast<int>((color >> 16u) & 0xffu);
    const int green = static_cast<int>((color >> 8u) & 0xffu);
    const int blue = static_cast<int>(color & 0xffu);
    const int highest = std::max({red, green, blue});
    const int lowest = std::min({red, green, blue});
    return highest - lowest > 35 && highest > 90;
}

int countChromaticPixels(const std::vector<uint32_t>& pixels,
                         int left,
                         int top,
                         int right,
                         int bottom) {
    int count = 0;
    for (int y = std::max(0, top); y < std::min(kHeight, bottom); ++y) {
        for (int x = std::max(0, left); x < std::min(kWidth, right); ++x) {
            if (isChromaticPixel(pixelAt(pixels, x, y))) {
                ++count;
            }
        }
    }
    return count;
}

void sendMouse(skui::Runtime& runtime,
               skui::EventType type,
               float x,
               float y,
               bool shift = false,
               bool ctrl = false) {
    skui::Event event;
    event.type = type;
    event.x = x;
    event.y = y;
    event.shiftKey = shift;
    event.ctrlKey = ctrl;
    if (type == skui::EventType::MouseDown ||
        type == skui::EventType::MouseDoubleClick ||
        type == skui::EventType::MouseUp) {
        event.button = skui::MouseButton::Left;
    }
    runtime.handleEvent(event);
}

void sendWheel(skui::Runtime& runtime, float x, float y, float delta, bool shift = false) {
    skui::Event event;
    event.type = skui::EventType::MouseWheel;
    event.x = x;
    event.y = y;
    event.wheelDelta = delta;
    event.shiftKey = shift;
    runtime.handleEvent(event);
}

void sendKey(skui::Runtime& runtime, unsigned key, bool shift = false, bool ctrl = false) {
    skui::Event event;
    event.type = skui::EventType::KeyDown;
    event.key = key;
    event.shiftKey = shift;
    event.ctrlKey = ctrl;
    runtime.handleEvent(event);
}

void sendText(skui::Runtime& runtime, std::string_view text) {
    skui::Event event;
    event.type = skui::EventType::TextInput;
    event.text = std::string(text);
    runtime.handleEvent(event);
}

void sendIme(skui::Runtime& runtime, skui::EventType type, std::string_view text = {}) {
    skui::Event event;
    event.type = type;
    event.text = std::string(text);
    runtime.handleEvent(event);
}

bool expect(bool condition, std::string_view message) {
    if (!condition) {
        std::cerr << "FAILED: " << message << "\n";
        return false;
    }
    return true;
}

bool testAlignedInput(const skui::RuntimeOptions& options) {
    constexpr std::string_view kDocument = R"html(
<html><head><style>
  .root { position:relative; width:140px; height:90px; background:#000000; }
  input {
    position:absolute; left:10px; top:10px; width:120px; height:34px;
    box-sizing:border-box; padding:4px 8px; border:0;
    background:#112233; color:#ffffff; font:16px Consolas;
  }
</style></head><body><div class="root">
  <input id="field" value="MMMM" placeholder="search">
</div></body></html>
)html";
    constexpr std::array<std::string_view, 5> kAlignments = {
        "text-align:left",
        "text-align:center",
        "text-align:right",
        "display:flex;justify-content:center",
        "display:flex;justify-content:flex-end",
    };

    bool ok = true;
    for (const std::string_view alignment : kAlignments) {
        skui::Runtime runtime(options);
        runtime.resize(kWidth, kHeight, 1.0f);
        if (!runtime.loadDocumentFromString(kDocument) ||
            !runtime.setStyleById("field", alignment)) {
            return expect(false, "aligned input document should load");
        }

        std::vector<uint32_t> pixels;
        if (!renderPixels(runtime, pixels)) {
            return false;
        }
        int textLeft = kWidth;
        int textRight = 0;
        for (int y = 10; y < 44; ++y) {
            for (int x = 10; x < 130; ++x) {
                if (isBrightPixel(pixelAt(pixels, x, y))) {
                    textLeft = std::min(textLeft, x);
                    textRight = std::max(textRight, x);
                }
            }
        }
        ok = expect(textLeft < textRight, "aligned input should draw its text") && ok;
        ok = expect(runtime.collapseSelection("field", 0),
                    "aligned input should accept a caret at the start") &&
             ok;
        const std::optional<skui::LayoutRect> startCaret = runtime.editingCaretRect();
        ok =
            expect(startCaret.has_value() && startCaret->x >= static_cast<float>(textLeft) - 3.0f &&
                       startCaret->x <= static_cast<float>(textLeft) + 1.0f,
                   "aligned input start caret should follow the drawn text") &&
            ok;
        ok = expect(runtime.collapseSelection("field", 4),
                    "aligned input should accept a caret at the end") &&
             ok;
        const std::optional<skui::LayoutRect> endCaret = runtime.editingCaretRect();
        ok = expect(endCaret.has_value() && endCaret->x >= static_cast<float>(textRight) - 1.0f &&
                        endCaret->x <= static_cast<float>(textRight) + 4.0f,
                    "aligned input end caret should follow the drawn text") &&
             ok;

        const float middleX = static_cast<float>(textLeft + textRight) * 0.5f;
        sendMouse(runtime, skui::EventType::MouseDown, middleX, 27.0f);
        sendMouse(runtime, skui::EventType::MouseUp, middleX, 27.0f);
        ok = expect(runtime.selection().focusOffset == 2,
                    "clicking the aligned text midpoint should select its midpoint") &&
             ok;
        const std::optional<skui::LayoutRect> clickedCaret = runtime.editingCaretRect();
        ok = expect(clickedCaret.has_value() && clickedCaret->x >= middleX - 3.0f &&
                        clickedCaret->x <= middleX + 3.0f,
                    "aligned input caret should stay at the mouse click") &&
             ok;

        sendMouse(runtime, skui::EventType::MouseDown, static_cast<float>(textLeft) - 2.0f, 27.0f);
        sendMouse(runtime, skui::EventType::MouseMove, static_cast<float>(textRight) + 3.0f, 27.0f);
        sendMouse(runtime, skui::EventType::MouseUp, static_cast<float>(textRight) + 3.0f, 27.0f);
        const skui::Selection selected = runtime.selection();
        ok = expect(selected.range.has_value() && selected.range->startOffset == 0 &&
                        selected.range->endOffset == 4,
                    "dragging across aligned input text should select the text") &&
             ok;
        ok = renderPixels(runtime, pixels) && ok;
        ok = expect(isChromaticPixel(pixelAt(pixels, static_cast<int>(middleX), 18)),
                    "aligned input selection should highlight the drawn text") &&
             ok;

        ok = expect(runtime.collapseSelection("field", 4),
                    "aligned input should collapse selection before IME") &&
             ok;
        sendIme(runtime, skui::EventType::ImeComposition, "MM");
        const std::optional<skui::LayoutRect> composingCaret = runtime.editingCaretRect();
        const float advance = startCaret.has_value() && endCaret.has_value()
                                  ? (endCaret->x - startCaret->x) * 0.25f
                                  : 0.0f;
        const bool centered = alignment.find("center") != std::string_view::npos;
        const bool rightAligned = alignment.find("right") != std::string_view::npos ||
                                  alignment.find("flex-end") != std::string_view::npos;
        const float expectedEnd =
            endCaret.has_value()
                ? endCaret->x + (rightAligned ? 0.0f : (centered ? advance : 2.0f * advance))
                : 0.0f;
        ok = expect(composingCaret.has_value() && composingCaret->x >= expectedEnd - 1.5f &&
                        composingCaret->x <= expectedEnd + 1.5f,
                    "aligned input IME caret should use the composed text alignment") &&
             ok;
        ok = renderPixels(runtime, pixels) && ok;
        const int underlineX = static_cast<int>(expectedEnd - advance);
        ok = expect(countBrightPixels(pixels, underlineX, 35, underlineX + 1, 39) > 0,
                    "aligned input IME underline should follow the composed text") &&
             ok;
        sendIme(runtime, skui::EventType::ImeEnd);

        ok = expect(runtime.setValueById("field", ""),
                    "aligned input should accept an empty value") &&
             ok;
        const std::optional<skui::LayoutRect> emptyCaret = runtime.editingCaretRect();
        const float expectedEmptyX = rightAligned ? 121.0f : (centered ? 70.0f : 18.0f);
        ok = expect(emptyCaret.has_value() && emptyCaret->x >= expectedEmptyX - 1.0f &&
                        emptyCaret->x <= expectedEmptyX + 1.0f,
                    "empty input caret should follow alignment independently of placeholder") &&
             ok;
    }
    return ok;
}

bool testReadOnlyMultilineDrag(const skui::RuntimeOptions& options) {
    constexpr std::string_view html = R"html(
<html><head><style>html, body { margin:0; width:240px; height:180px; }</style></head><body>
  <div id="drag-host" contenteditable="true" aria-readonly="true"
       style="display:flex;flex-direction:column;width:120px;height:140px">
    <selectable id="lines" style="width:100px;font-size:16px;line-height:1.25"
        value="abc&#10;def&#10;ghi"></selectable>
    <img contenteditable="false" style="width:60px;height:24px">
  </div>
</body></html>)html";
    skui::Runtime runtime(options);
    runtime.resize(240, 180, 1.0f);
    if (!expect(runtime.loadDocumentFromString(html, ""), "mixed document should load")) {
        return false;
    }
    const auto drag = [&](float from, float to) {
        sendMouse(runtime, skui::EventType::MouseDown, 2.0f, from);
        sendMouse(runtime, skui::EventType::MouseMove, 2.0f, to);
        sendMouse(runtime, skui::EventType::MouseUp, 2.0f, to);
        return runtime.selection();
    };
    const auto forward = drag(9.0f, 49.0f);
    const auto backward = drag(49.0f, 9.0f);
    bool ok = expect(forward.anchorOffset == 0 && forward.focusOffset == 8 &&
                         backward.anchorOffset == 8 && backward.focusOffset == 0,
                     "read-only mixed document drag should hit distinct visual lines");
    ok = expect(runtime.setValueById("lines", "多行文本加图片的情况下也可以选择跨行内容"),
                "wrapped mixed text should be editable by the host") && ok;
    const auto wrapped = drag(9.0f, 29.0f);
    return expect(wrapped.anchorOffset == 0 && wrapped.focusOffset >= 3 &&
                      wrapped.focusOffset % 3 == 0 && wrapped.focusNodeId == "lines",
                  "wrapped Chinese text should select by visual line and UTF-8 boundary") && ok;
}

bool testRichClipboard(const skui::RuntimeOptions& baseOptions) {
    constexpr std::string_view kClipboardHtml = R"html(
<html><body>
  <div id="clipboard-host" contenteditable="true" aria-readonly="true">
    <p id="clipboard-before">before</p>
    <div id="clipboard-image" contenteditable="false"
         data-clipboard-kind="image"
         data-clipboard-path="C:/fixtures/reference image.png"
         data-clipboard-name="reference image.png"></div>
    <p id="clipboard-middle">middle</p>
    <div id="clipboard-file" contenteditable="false"
         data-clipboard-kind="file"
         data-clipboard-path="C:/fixtures/specification.txt"
         data-clipboard-name="specification.txt"></div>
    <p id="clipboard-after">after</p>
  </div>
</body></html>
)html";

    skui::ClipboardContent copiedContent;
    skui::RuntimeOptions copyOptions = baseOptions;
    copyOptions.writeClipboardContent =
        [&](const skui::ClipboardContent& content) {
            copiedContent = content;
        };
    skui::Runtime copyRuntime(copyOptions);
    copyRuntime.resize(400, 240, 1.0f);

    bool ok = expect(copyRuntime.loadDocumentFromString(kClipboardHtml),
                     "clipboard document should load");
    ok = expect(copyRuntime.setSelectionBaseAndExtent(
                    "clipboard-before", 0, "clipboard-after", 5),
                "clipboard selection should span ordered text and attachments") &&
         ok;
    sendKey(copyRuntime, 'C', false, true);
    ok = expect(copiedContent.items.size() == 5u,
                "rich clipboard copy should expose five ordered items") &&
         ok;
    if (copiedContent.items.size() == 5u) {
        ok = expect(copiedContent.items[0].type ==
                        skui::ClipboardItemType::Text &&
                        copiedContent.items[1].type ==
                        skui::ClipboardItemType::Image &&
                        copiedContent.items[2].type ==
                        skui::ClipboardItemType::Text &&
                        copiedContent.items[3].type ==
                        skui::ClipboardItemType::File &&
                        copiedContent.items[4].type ==
                        skui::ClipboardItemType::Text,
                    "rich clipboard item types should retain document order") &&
             ok;
        ok = expect(copiedContent.items[0].text == "before" &&
                        copiedContent.items[1].source ==
                            "C:/fixtures/reference image.png" &&
                        copiedContent.items[2].text == "\nmiddle" &&
                        copiedContent.items[3].source ==
                            "C:/fixtures/specification.txt" &&
                        copiedContent.items[4].text == "\nafter",
                    "rich clipboard item values should retain document order") &&
             ok;
    }
    const std::size_t imagePosition = copiedContent.html.find("<img ");
    const std::size_t middlePosition = copiedContent.html.find("middle");
    const std::size_t filePosition = copiedContent.html.find("<a ");
    ok = expect(imagePosition < middlePosition &&
                    middlePosition < filePosition,
                "standard clipboard HTML should retain document order") &&
         ok;
    ok = expect(copiedContent.filePaths ==
                    std::vector<std::string>{
                        "C:/fixtures/reference image.png",
                        "C:/fixtures/specification.txt",
                    },
                "CF_HDROP fallback paths should include selected attachments") &&
         ok;

    skui::RuntimeOptions readOptions = baseOptions;
    readOptions.readClipboardContent = [&] {
        skui::ClipboardContent content = copiedContent;
        content.items.clear();
        return content;
    };
    skui::Runtime readRuntime(readOptions);
    const skui::ClipboardContent parsedContent =
        readRuntime.readClipboardContent();
    ok = expect(parsedContent.items.size() == 5u,
                "standard clipboard HTML should round-trip five items") &&
         ok;
    if (parsedContent.items.size() == 5u) {
        ok = expect(parsedContent.items[0].text == "before" &&
                        parsedContent.items[1].type ==
                            skui::ClipboardItemType::Image &&
                        parsedContent.items[2].text == "\nmiddle" &&
                        parsedContent.items[3].type ==
                            skui::ClipboardItemType::File &&
                        parsedContent.items[4].text == "\nafter",
                    "parsed standard clipboard HTML should retain item order") &&
             ok;
    }

    readOptions.readClipboardContent = [] {
        skui::ClipboardContent content;
        content.html =
            "<p>Hello <strong>world</strong></p>"
            "<img src=\"file:///C:/fixtures/picture.png\" alt=\"picture\">"
            "<p>after</p>";
        return content;
    };
    skui::Runtime standardHtmlRuntime(readOptions);
    const skui::ClipboardContent standardHtmlContent =
        standardHtmlRuntime.readClipboardContent();
    ok = expect(standardHtmlContent.items.size() == 3u,
                "standard HTML should parse text, image, and trailing text") &&
         ok;
    if (standardHtmlContent.items.size() == 3u) {
        ok = expect(standardHtmlContent.items[0].text == "Hello world\n" &&
                        standardHtmlContent.items[1].type ==
                            skui::ClipboardItemType::Image &&
                        standardHtmlContent.items[2].text == "\nafter",
                    "standard HTML should preserve inline whitespace and blocks") &&
             ok;
    }

    readOptions.readClipboardContent = [] {
        skui::ClipboardContent content;
        content.text = "https://www.bilibili.com/";
        content.html = R"html(
<html><body>
<!--StartFragment--><a href="https://www.bilibili.com/">哔哩哔哩 - bilibili</a><!--EndFragment-->
</body></html>
)html";
        return content;
    };
    skui::Runtime browserLinkRuntime(readOptions);
    const skui::ClipboardContent browserLinkContent =
        browserLinkRuntime.readClipboardContent();
    ok = expect(browserLinkContent.items.size() == 1u &&
                    browserLinkContent.items[0].type ==
                        skui::ClipboardItemType::Text &&
                    browserLinkContent.items[0].text ==
                        "https://www.bilibili.com/",
                "browser address bar link paste should prefer plain URL over HTML title") &&
         ok;
    return ok;
}

bool writeBytesFixture(const std::filesystem::path& path, const unsigned char* data, size_t size) {
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return file.good();
}

bool writeTextFixture(const std::filesystem::path& path, std::string_view text) {
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        return false;
    }
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    return file.good();
}

bool writeRedBmpFixture(const std::filesystem::path& path) {
    static constexpr unsigned char kRedBmp[] = {
        0x42, 0x4D, 0x3A, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x36, 0x00, 0x00, 0x00, 0x28, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x18, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x13, 0x0B,
        0x00, 0x00, 0x13, 0x0B, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xFF, 0x00,
    };
    return writeBytesFixture(path, kRedBmp, sizeof(kRedBmp));
}

SkPixmap redFixturePixmap() {
    static constexpr std::array<unsigned char, 16> kRedRgba = {
        0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0xFF,
        0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0xFF,
    };
    static const SkImageInfo kInfo =
        SkImageInfo::Make(2, 2, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    return SkPixmap(kInfo, kRedRgba.data(), 2u * 4u);
}

bool writeSkDataFixture(const std::filesystem::path& path, sk_sp<SkData> data) {
    if (!data || data->size() == 0) {
        return false;
    }
    return writeBytesFixture(path,
                             static_cast<const unsigned char*>(data->data()),
                             data->size());
}

bool writeRedPngFixture(const std::filesystem::path& path) {
    SkPngEncoder::Options options;
    return writeSkDataFixture(path, SkPngEncoder::Encode(redFixturePixmap(), options));
}

std::string redPngDataUrl() {
    SkPngEncoder::Options options;
    const sk_sp<SkData> png = SkPngEncoder::Encode(redFixturePixmap(), options);
    if (!png || png->size() == 0) {
        return {};
    }

    std::string base64(SkBase64::EncodedSize(png->size()), '\0');
    SkBase64::Encode(png->data(), png->size(), base64.data());
    return "data:image/png;base64," + base64;
}

bool writeSolidPngFixture(const std::filesystem::path& path,
                          unsigned char red,
                          unsigned char green,
                          unsigned char blue) {
    const std::array<unsigned char, 16> rgba = {
        red, green, blue, 0xFF, red, green, blue, 0xFF,
        red, green, blue, 0xFF, red, green, blue, 0xFF,
    };
    const SkImageInfo info = SkImageInfo::Make(2, 2, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    SkPixmap pixmap(info, rgba.data(), 2u * 4u);
    SkPngEncoder::Options options;
    return writeSkDataFixture(path, SkPngEncoder::Encode(pixmap, options));
}

bool writeBluePngFixture(const std::filesystem::path& path) {
    return writeSolidPngFixture(path, 0x00, 0x00, 0xFF);
}

bool writeSemiTransparentSrgbPngFixture(const std::filesystem::path& path) {
    static constexpr std::array<unsigned char, 16> kRgba = {
        166, 255, 253, 128, 166, 255, 253, 128,
        166, 255, 253, 128, 166, 255, 253, 128,
    };
    const SkImageInfo info = SkImageInfo::Make(2,
                                               2,
                                               kRGBA_8888_SkColorType,
                                               kUnpremul_SkAlphaType,
                                               SkColorSpace::MakeSRGB());
    const SkPixmap pixmap(info, kRgba.data(), 2u * 4u);
    SkPngEncoder::Options options;
    return writeSkDataFixture(path, SkPngEncoder::Encode(pixmap, options));
}

bool writeSpritePngFixture(const std::filesystem::path& path) {
    std::array<unsigned char, 64> rgba{};
    const auto fillFrame = [&rgba](int frameX,
                                   int frameY,
                                   unsigned char red,
                                   unsigned char green,
                                   unsigned char blue) {
        for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 2; ++x) {
                const int pixelX = frameX * 2 + x;
                const int pixelY = frameY * 2 + y;
                const size_t offset =
                    (static_cast<size_t>(pixelY) * 4u +
                     static_cast<size_t>(pixelX)) *
                    4u;
                rgba[offset] = red;
                rgba[offset + 1] = green;
                rgba[offset + 2] = blue;
                rgba[offset + 3] = 0xFF;
            }
        }
    };
    fillFrame(0, 0, 0xFF, 0x00, 0x00);
    fillFrame(1, 0, 0x00, 0xFF, 0x00);
    fillFrame(0, 1, 0x00, 0x00, 0xFF);
    fillFrame(1, 1, 0xFF, 0xFF, 0xFF);

    const SkImageInfo info =
        SkImageInfo::Make(4, 4, kRGBA_8888_SkColorType, kPremul_SkAlphaType);
    SkPixmap pixmap(info, rgba.data(), 4u * 4u);
    SkPngEncoder::Options options;
    return writeSkDataFixture(path,
                              SkPngEncoder::Encode(pixmap, options));
}

bool writeRedJpegFixture(const std::filesystem::path& path) {
    SkJpegEncoder::Options options;
    options.fQuality = 95;
    return writeSkDataFixture(path, SkJpegEncoder::Encode(redFixturePixmap(), options));
}

bool writeRedWebpFixture(const std::filesystem::path& path) {
    SkWebpEncoder::Options options;
    options.fCompression = SkWebpEncoder::Compression::kLossless;
    return writeSkDataFixture(path, SkWebpEncoder::Encode(redFixturePixmap(), options));
}

#ifdef _WIN32
LRESULT CALLBACK testWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

class TestWin32Window {
public:
    TestWin32Window() {
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = testWindowProc;
        wc.lpszClassName = L"SkuiInteractionTestsWindow";
        if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return;
        }
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW,
                                wc.lpszClassName,
                                L"SkuiInteractionTestsWindow",
                                WS_OVERLAPPEDWINDOW,
                                0,
                                0,
                                80,
                                60,
                                nullptr,
                                nullptr,
                                wc.hInstance,
                                nullptr);
        if (hwnd_) {
            ShowWindow(hwnd_, SW_SHOWNORMAL);
            UpdateWindow(hwnd_);
        }
    }

    ~TestWin32Window() {
        if (hwnd_) {
            DestroyWindow(hwnd_);
        }
    }

    TestWin32Window(const TestWin32Window&) = delete;
    TestWin32Window& operator=(const TestWin32Window&) = delete;

    [[nodiscard]] HWND hwnd() const {
        return hwnd_;
    }

private:
    HWND hwnd_ = nullptr;
};
#endif

}  // namespace

int main() {
    constexpr std::string_view html = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .tile {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 80px;
      height: 40px;
      background-color: #112233;
    }
    .tile:hover {
      background-color: #334455;
    }
    .tile:active {
      background-color: #556677;
    }
    .selected {
      background-color: #778899;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="tile" class="tile" data-action="tile-click"></div>
  </div>
</body>
</html>
)html";

    skui::RuntimeOptions options;
    options.clearColor = SK_ColorBLACK;

    bool ok = true;
    {
        constexpr int compositeWidth = 80;
        constexpr int compositeHeight = 40;
        constexpr std::string_view redHtml = R"html(
<html><body style="width:20px;height:20px;background-color:#ff0000"></body></html>
)html";
        constexpr std::string_view greenHtml = R"html(
<html><body style="width:20px;height:20px;background-color:#00ff00"></body></html>
)html";

        skui::RuntimeOptions redOptions = options;
        redOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime redRuntime(redOptions);
        redRuntime.resize(20, 20, 1.0f);
        ok = expect(redRuntime.loadDocumentFromString(redHtml),
                    "red composite document should load") && ok;

        skui::RuntimeOptions greenOptions = options;
        greenOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime greenRuntime(greenOptions);
        greenRuntime.resize(20, 20, 1.0f);
        ok = expect(greenRuntime.loadDocumentFromString(greenHtml),
                    "green composite document should load") && ok;

        skui::RuntimeOptions transparentOptions = options;
        transparentOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime transparentRuntime(transparentOptions);
        transparentRuntime.resize(20, 20, 1.0f);
        ok = expect(
                 transparentRuntime.loadDocumentFromString("<html><body></body></html>"),
                 "transparent composite document should load") && ok;

        std::vector<uint32_t> compositePixels(
            static_cast<size_t>(compositeWidth) * compositeHeight,
            solidColor(0, 0, 255));
        const SkImageInfo compositeInfo = SkImageInfo::Make(
            compositeWidth,
            compositeHeight,
            kBGRA_8888_SkColorType,
            kPremul_SkAlphaType);
        const sk_sp<SkSurface> compositeSurface = SkSurfaces::WrapPixels(
            compositeInfo,
            compositePixels.data(),
            static_cast<size_t>(compositeWidth) * sizeof(uint32_t));
        ok = expect(compositeSurface != nullptr,
                    "shared composite surface should be created") && ok;
        if (compositeSurface) {
            redRuntime.renderInto(
                *compositeSurface->getCanvas(),
                skui::RuntimeRenderRegion{5.0f, 5.0f, true});
            greenRuntime.renderInto(
                *compositeSurface->getCanvas(),
                skui::RuntimeRenderRegion{35.0f, 10.0f, true});
            transparentRuntime.renderInto(
                *compositeSurface->getCanvas(),
                skui::RuntimeRenderRegion{5.0f, 5.0f, true});

            ok = expect(isMostlyBlue(pixelAt(compositePixels, compositeWidth, 0, 0)),
                        "renderInto should preserve pixels outside view regions") && ok;
            ok = expect(isMostlyRed(pixelAt(compositePixels, compositeWidth, 10, 10)),
                        "transparent runtime should preserve the lower runtime") && ok;
            ok = expect(isMostlyGreen(pixelAt(compositePixels, compositeWidth, 40, 15)),
                        "second runtime should coexist on the shared surface") && ok;
        }
    }

    {
        skui::RuntimeOptions scaledOptions = options;
        scaledOptions.scale = 1.5f;
        scaledOptions.textScale = 1.25f;
        skui::Runtime scaledRuntime(scaledOptions);
        scaledRuntime.resize(300, 150, 2.0f);

        ok = expect(scaledRuntime.dpiScale() == 2.0f, "dpiScale should keep platform scale") && ok;
        ok = expect(scaledRuntime.scale() > 1.49f && scaledRuntime.scale() < 1.51f,
                    "runtime scale should expose user scale") && ok;
        ok = expect(scaledRuntime.textScale() > 1.24f &&
                        scaledRuntime.textScale() < 1.26f,
                    "runtime text scale should expose configured text scale") && ok;
        ok = expect(scaledRuntime.effectiveScale() > 3.74f &&
                        scaledRuntime.effectiveScale() < 3.76f,
                    "effective scale should combine dpi, user, and text scales") && ok;
        ok = expect(skui::runtimeLogicalWidth(scaledRuntime) == 80,
                    "logical width should include text scale") && ok;
        ok = expect(skui::runtimeLogicalHeight(scaledRuntime) == 40,
                    "logical height should include text scale") && ok;

        scaledRuntime.setTextScale(1.5f);
        ok = expect(scaledRuntime.textScale() > 1.49f &&
                        scaledRuntime.textScale() < 1.51f,
                    "setTextScale should update text scale") && ok;
        ok = expect(scaledRuntime.effectiveScale() > 4.49f &&
                        scaledRuntime.effectiveScale() < 4.51f,
                    "text scale should update the content scale") && ok;
        ok = expect(skui::runtimeLogicalWidth(scaledRuntime) == 67,
                    "setTextScale should update logical width") && ok;

        scaledRuntime.setScale(0.5f);
        ok = expect(scaledRuntime.effectiveScale() > 1.49f &&
                        scaledRuntime.effectiveScale() < 1.51f,
                    "setScale should update effective scale") && ok;
        ok = expect(skui::runtimeLogicalWidth(scaledRuntime) == 200,
                    "setScale should update logical width") && ok;

        scaledRuntime.setTextScale(0.0f);
        ok = expect(scaledRuntime.textScale() > 0.09f &&
                        scaledRuntime.textScale() < 0.11f,
                    "text scale should clamp invalid small values") && ok;
    }
    {
        constexpr std::string_view textScaleHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .label {
      position: absolute;
      left: 4px;
      top: 4px;
      color: #ffffff;
      font-size: 10px;
    }
    .marker {
      position: absolute;
      left: 50px;
      top: 10px;
      width: 20px;
      height: 20px;
      background-color: #ff0000;
    }
  </style>
</head>
<body>
  <div class="root">
    <span class="label">Text scale</span>
    <div class="marker" data-action="scaled-marker"></div>
  </div>
</body>
</html>
)html";

        skui::Runtime textScaleRuntime(options);
        textScaleRuntime.resize(kWidth, kHeight, 1.0f);
        if (!textScaleRuntime.loadDocumentFromString(textScaleHtml, "")) {
            std::cerr << "text scale load failed: "
                      << textScaleRuntime.lastError() << "\n";
            return 1;
        }
        int markerClicks = 0;
        textScaleRuntime.setElementEventCallback(
            [&](const skui::ElementEvent& event) {
                if (event.type == skui::ElementEventType::Click &&
                    event.action == "scaled-marker") {
                    ++markerClicks;
                }
            });

        std::vector<uint32_t> normalTextPixels;
        std::vector<uint32_t> scaledTextPixels;
        ok = renderPixels(textScaleRuntime, normalTextPixels) && ok;
        textScaleRuntime.setTextScale(2.0f);
        ok = renderPixels(textScaleRuntime, scaledTextPixels) && ok;
        const int normalTextPixelCount =
            countBrightPixels(normalTextPixels, 0, 0, 100, 60);
        const int scaledTextPixelCount =
            countBrightPixels(scaledTextPixels, 0, 0, 100, 60);
        ok = expect(scaledTextPixelCount > normalTextPixelCount + 20,
                    "text scale should enlarge rendered text") && ok;
        const uint32_t red = solidColor(255, 0, 0);
        ok = expect(pixelAt(normalTextPixels, 55, 15) == red &&
                        pixelAt(scaledTextPixels, 55, 15) != red &&
                        pixelAt(scaledTextPixels, 115, 30) == red,
                    "text scale should uniformly scale non-text geometry") && ok;
        sendMouse(textScaleRuntime, skui::EventType::MouseDown, 55.0f, 15.0f);
        sendMouse(textScaleRuntime, skui::EventType::MouseUp, 55.0f, 15.0f);
        ok = expect(markerClicks == 0,
                    "text scale should remove the old physical hit target") && ok;
        sendMouse(textScaleRuntime, skui::EventType::MouseDown, 115.0f, 30.0f);
        sendMouse(textScaleRuntime, skui::EventType::MouseUp, 115.0f, 30.0f);
        ok = expect(markerClicks == 1,
                    "text scale should update the physical hit target") && ok;
    }
    {
        constexpr std::string_view emojiFallbackHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    body {
      width: 140px;
      height: 90px;
      background-color: #ffffff;
      color: #111111;
    }
    .emoji {
      font-size: 42px;
      height: 50px;
    }
    .mixed {
      font-size: 22px;
      height: 32px;
    }
  </style>
</head>
<body>
  <div class="emoji">😂</div>
  <div class="mixed">中文A😂B</div>
</body>
</html>
)html";

        skui::Runtime emojiFallbackRuntime(options);
        emojiFallbackRuntime.resize(kWidth, kHeight, 1.0f);
        if (!emojiFallbackRuntime.loadDocumentFromString(emojiFallbackHtml, "")) {
            std::cerr << "emoji fallback load failed: "
                      << emojiFallbackRuntime.lastError() << "\n";
            return 1;
        }

        std::vector<uint32_t> emojiFallbackPixels;
        ok = renderPixels(emojiFallbackRuntime, emojiFallbackPixels) && ok;
#ifdef _WIN32
        ok = expect(
                 countChromaticPixels(emojiFallbackPixels, 0, 0, kWidth, kHeight) > 20,
                 "emoji fallback should render Windows color emoji glyphs") &&
             ok;
#endif
    }
    {
        constexpr std::string_view browserRootHtml = R"html(
<!doctype html>
<html id="document-root">
<head>
  <style>
    html {
      background-color: #112233;
    }
    body {
      background-color: #445566;
      width: 40px;
      height: 30px;
    }
  </style>
</head>
<body id="document-body"></body>
</html>
)html";

        skui::Runtime browserRootRuntime(options);
        browserRootRuntime.resize(120, 80, 1.0f);
        if (!browserRootRuntime.loadDocumentFromString(browserRootHtml, "")) {
            std::cerr << "browser root load failed: " << browserRootRuntime.lastError() << "\n";
            return 1;
        }
        uint32_t bodyPixel = 0;
        uint32_t htmlPixel = 0;
        ok = renderPixel(browserRootRuntime, 10, 10, bodyPixel) && ok;
        ok = renderPixel(browserRootRuntime, 80, 60, htmlPixel) && ok;
        ok = expect(bodyPixel == solidColor(0x44, 0x55, 0x66),
                    "body should remain a styleable document node") && ok;
        ok = expect(htmlPixel == solidColor(0x11, 0x22, 0x33),
                    "html should remain the viewport-sized document root") && ok;

        constexpr std::string_view autoBodyHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html {
      background-color: #112233;
    }
    .screen {
      flex-grow: 1;
      position: relative;
    }
    .panel {
      position: absolute;
      left: 10px;
      top: 10px;
      right: 10px;
      bottom: 10px;
      background-color: #ff0000;
    }
  </style>
</head>
<body>
  <div class="screen">
    <div class="panel"></div>
  </div>
</body>
</html>
)html";

        skui::Runtime autoBodyRuntime(options);
        autoBodyRuntime.resize(120, 80, 1.0f);
        if (!autoBodyRuntime.loadDocumentFromString(autoBodyHtml, "")) {
            std::cerr << "auto body load failed: " << autoBodyRuntime.lastError() << "\n";
            return 1;
        }
        uint32_t collapsedPanelPixel = 0;
        ok = renderPixel(autoBodyRuntime, 20, 20, collapsedPanelPixel) && ok;
        ok = expect(collapsedPanelPixel == solidColor(0x11, 0x22, 0x33),
                    "auto-height body should not lend viewport height to flex-grow descendants") && ok;
    }
    {
        skui::Runtime runtime(options);
        runtime.resize(kWidth, kHeight, 1.0f);

        int clickCount = 0;
        std::string lastAction;
        skui::ElementEvent lastClickEvent;
        runtime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Click) {
                ++clickCount;
                lastAction = event.action;
                lastClickEvent = event;
                runtime.addClassById(event.id, "selected");
            }
        });

        if (!runtime.loadDocumentFromString(html, "")) {
            std::cerr << "load failed: " << runtime.lastError() << "\n";
            return 1;
        }
        uint32_t normal = 0;
        uint32_t hover = 0;
        uint32_t active = 0;
        uint32_t selected = 0;

        ok = renderPixel(runtime, 20, 20, normal) && ok;
        sendMouse(runtime, skui::EventType::MouseMove, 20.0f, 20.0f);
        ok = renderPixel(runtime, 20, 20, hover) && ok;
        sendMouse(runtime, skui::EventType::MouseDown, 20.0f, 20.0f);
        ok = renderPixel(runtime, 20, 20, active) && ok;
        sendMouse(runtime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = renderPixel(runtime, 20, 20, selected) && ok;
        ok = expect(normal != hover, "div:hover should change rendered output") && ok;
        ok = expect(hover != active, "div:active should change rendered output") && ok;
        ok = expect(clickCount == 1, "click should be emitted for data-action div") && ok;
        ok = expect(lastAction == "tile-click", "click action should be routed from data-action") && ok;
        ok = expect(lastClickEvent.elementX == 10.0f &&
                        lastClickEvent.elementY == 10.0f &&
                        lastClickEvent.elementWidth == 80.0f &&
                        lastClickEvent.elementHeight == 40.0f,
                    "element events should include the target layout bounds") && ok;
        ok = expect(runtime.hasClassById("tile", "selected"), "click callback should be able to mutate classes") && ok;
        ok = expect(selected != normal, "class mutation after click should repaint") && ok;
        ok = runtime.setTextById("tile", "label") && ok;
        int actionMoves = 0;
        runtime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::MouseMove && event.action == "tile-click") {
                ++actionMoves;
            }
        });
        sendMouse(runtime, skui::EventType::MouseMove, 20.0f, 20.0f);
        ok = expect(actionMoves == 1, "mouse move should be emitted for data-action elements") && ok;
    }
    {
        constexpr std::string_view pointerCaptureHtml = R"html(
<!doctype html>
<html><head><style>
html, body, .surface {
  position: relative;
  width: 140px;
  height: 90px;
  margin: 0;
}
.track {
  position: absolute;
  left: 10px;
  top: 10px;
  width: 80px;
  height: 20px;
}
</style></head><body>
  <div class="surface" data-action="surface">
    <div class="track" data-action="track"></div>
  </div>
</body></html>
)html";

        skui::Runtime pointerCaptureRuntime(options);
        pointerCaptureRuntime.resize(kWidth, kHeight, 1.0f);
        if (!pointerCaptureRuntime.loadDocumentFromString(pointerCaptureHtml, "")) {
            std::cerr << "pointer capture load failed: "
                      << pointerCaptureRuntime.lastError() << "\n";
            return 1;
        }
        std::string capturedMoveAction;
        std::string capturedUpAction;
        pointerCaptureRuntime.setElementEventCallback(
            [&](const skui::ElementEvent& event) {
                if (event.type == skui::ElementEventType::MouseMove) {
                    capturedMoveAction = event.action;
                } else if (event.type == skui::ElementEventType::MouseUp) {
                    capturedUpAction = event.action;
                }
            });
        sendMouse(pointerCaptureRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
        sendMouse(pointerCaptureRuntime, skui::EventType::MouseMove, 120.0f, 70.0f);
        sendMouse(pointerCaptureRuntime, skui::EventType::MouseUp, 120.0f, 70.0f);
        ok = expect(capturedMoveAction == "track",
                    "pointer drag should stay captured by the pressed action") && ok;
        ok = expect(capturedUpAction == "track",
                    "mouse up should return to the pressed action after leaving it") && ok;
    }
    {
        constexpr std::string_view transformedHitHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body {
      margin: 0;
    }
    .transform-root {
      position: relative;
      width: 140px;
      height: 90px;
    }
    .rotated-button {
      position: absolute;
      left: 50px;
      top: 15px;
      width: 20px;
      height: 60px;
      transform-origin: 50% 50%;
      transform: rotate(90deg);
      background-color: #00ff00;
    }
  </style>
</head>
<body>
  <div class="transform-root">
    <div class="rotated-button" data-action="rotated-button"></div>
  </div>
</body>
</html>
)html";

        int transformedClicks = 0;
        skui::Runtime transformedHitRuntime(options);
        transformedHitRuntime.resize(kWidth, kHeight, 1.0f);
        transformedHitRuntime.setElementEventCallback(
            [&](const skui::ElementEvent& event) {
                if (event.type == skui::ElementEventType::Click &&
                    event.action == "rotated-button") {
                    ++transformedClicks;
                }
            });
        ok = expect(transformedHitRuntime.loadDocumentFromString(transformedHitHtml),
                    "transformed hit-test document should load") && ok;

        sendMouse(transformedHitRuntime, skui::EventType::MouseDown, 35.0f, 45.0f);
        sendMouse(transformedHitRuntime, skui::EventType::MouseUp, 35.0f, 45.0f);
        ok = expect(transformedClicks == 1,
                    "rotated element should hit inside its transformed visual bounds") && ok;
        sendMouse(transformedHitRuntime, skui::EventType::MouseDown, 60.0f, 20.0f);
        sendMouse(transformedHitRuntime, skui::EventType::MouseUp, 60.0f, 20.0f);
        ok = expect(transformedClicks == 1,
                    "rotated element should not hit its stale untransformed bounds") && ok;
    }

    constexpr std::string_view zIndexHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .layer {
      position: absolute;
      top: 10px;
      width: 40px;
      height: 40px;
    }
    .higher {
      left: 10px;
      z-index: 2;
      background-color: #ff0000;
    }
    .lower {
      left: 10px;
      z-index: -1;
      background-color: #0000ff;
    }
    .tie-first {
      left: 70px;
      z-index: auto;
      background-color: #00ff00;
    }
    .tie-last {
      left: 70px;
      background-color: #ffff00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="higher" class="layer higher" data-action="higher"></div>
    <div id="lower" class="layer lower" data-action="lower"></div>
    <div id="tie-first" class="layer tie-first" data-action="tie-first"></div>
    <div id="tie-last" class="layer tie-last" data-action="tie-last"></div>
  </div>
</body>
</html>
)html";
    {
        skui::Runtime zIndexRuntime(options);
        zIndexRuntime.resize(kWidth, kHeight, 1.0f);
        if (!zIndexRuntime.loadDocumentFromString(zIndexHtml, "")) {
            std::cerr << "z-index document load failed: "
                      << zIndexRuntime.lastError() << "\n";
            return 1;
        }

        std::string clickedAction;
        zIndexRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Click) {
                clickedAction = event.action;
            }
        });

        uint32_t higherPixel = 0;
        uint32_t tiePixel = 0;
        ok = renderPixel(zIndexRuntime, 20, 20, higherPixel) && ok;
        ok = renderPixel(zIndexRuntime, 80, 20, tiePixel) && ok;
        ok = expect(higherPixel == solidColor(0xFF, 0x00, 0x00),
                    "larger z-index should paint above a later sibling") && ok;
        ok = expect(tiePixel == solidColor(0xFF, 0xFF, 0x00),
                    "equal z-index should preserve DOM paint order") && ok;

        sendMouse(zIndexRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
        sendMouse(zIndexRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = expect(clickedAction == "higher",
                    "hit testing should follow z-index paint order") && ok;

        ok = zIndexRuntime.setStyleById("higher", "z-index:-2;") && ok;
        uint32_t updatedPixel = 0;
        ok = renderPixel(zIndexRuntime, 20, 20, updatedPixel) && ok;
        ok = expect(updatedPixel == solidColor(0x00, 0x00, 0xFF),
                    "runtime z-index changes should update paint order") && ok;

        clickedAction.clear();
        sendMouse(zIndexRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
        sendMouse(zIndexRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = expect(clickedAction == "lower",
                    "runtime z-index changes should update hit testing") && ok;

        ok = zIndexRuntime.setStyleById("higher", "z-index:auto;") && ok;
        uint32_t autoPixel = 0;
        ok = renderPixel(zIndexRuntime, 20, 20, autoPixel) && ok;
        ok = expect(autoPixel == solidColor(0xFF, 0x00, 0x00),
                    "z-index:auto should restore the default zero layer") && ok;
    }

    constexpr std::string_view eventMutationTransitionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .item {
      width: 80px;
      height: 20px;
      background-color: #0044ff;
      transition: height 100ms ease-in-out;
    }
    .item.active {
      height: 60px;
    }
  </style>
</head>
<body>
  <div class="root">
    <button id="first" class="item active"></button>
    <button id="second" class="item" data-action="select-second"></button>
  </div>
</body>
</html>
)html";
    {
        bool insideClickCallback = false;
        bool requestedRedrawInsideClickCallback = false;
        skui::RuntimeOptions eventMutationOptions = options;
        eventMutationOptions.requestRedraw = [&] {
            requestedRedrawInsideClickCallback =
                requestedRedrawInsideClickCallback || insideClickCallback;
        };

        skui::Runtime eventMutationRuntime(eventMutationOptions);
        eventMutationRuntime.resize(kWidth, kHeight, 1.0f);
        if (!eventMutationRuntime.loadDocumentFromString(eventMutationTransitionHtml, "")) {
            std::cerr << "event mutation transition load failed: "
                      << eventMutationRuntime.lastError() << "\n";
            return 1;
        }
        eventMutationRuntime.setElementEventCallback(
            [&](const skui::ElementEvent& event) {
                if (event.type != skui::ElementEventType::Click ||
                    event.action != "select-second") {
                    return;
                }

                insideClickCallback = true;
                {
                    skui::RuntimeUpdateBatch update(eventMutationRuntime);
                    eventMutationRuntime.removeClassById("first", "active");
                    eventMutationRuntime.addClassById("second", "active");
                }
                insideClickCallback = false;
            });

        sendMouse(eventMutationRuntime,
                  skui::EventType::MouseDown,
                  20.0f,
                  70.0f);
        sendMouse(eventMutationRuntime,
                  skui::EventType::MouseUp,
                  20.0f,
                  70.0f);
        ok = expect(!requestedRedrawInsideClickCallback,
                    "event callback mutations should commit after pointer state updates") && ok;
        ok = expect(!eventMutationRuntime.hasClassById("first", "active") &&
                        eventMutationRuntime.hasClassById("second", "active"),
                    "event callback class mutations should remain applied") && ok;
    }

    constexpr std::string_view eventRemovalHtml = R"html(
<!doctype html>
<html>
<body>
  <div id="removal-root" style="width:140px;height:90px;background-color:#000000">
    <button id="remove-target" data-action="remove-target" style="width:80px;height:40px;background-color:#335577"></button>
  </div>
</body>
</html>
)html";
    {
        skui::Runtime eventRemovalRuntime(options);
        eventRemovalRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(
                 eventRemovalRuntime.loadDocumentFromString(eventRemovalHtml),
                 "event removal document should load") &&
             ok;
        eventRemovalRuntime.setElementEventCallback(
            [&](const skui::ElementEvent& event) {
                if (event.type != skui::ElementEventType::Click ||
                    event.action != "remove-target") {
                    return;
                }
                (void)eventRemovalRuntime.removeElementById("remove-target");
                (void)eventRemovalRuntime.appendHtmlById(
                    "removal-root",
                    R"html(<button id="replacement-target" style="width:80px;height:40px;background-color:#557799"></button>)html");
            });
        sendMouse(eventRemovalRuntime,
                  skui::EventType::MouseDown,
                  20.0f,
                  20.0f);
        sendMouse(eventRemovalRuntime,
                  skui::EventType::MouseUp,
                  20.0f,
                  20.0f);
        ok = expect(
                 !eventRemovalRuntime.hasClassById("remove-target", "active") &&
                     eventRemovalRuntime.childElementIdsById("removal-root") ==
                         std::vector<std::string>{"replacement-target"},
                 "click callbacks should safely remove their event target") &&
             ok;
    }

    constexpr std::string_view buttonActionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .button {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 80px;
      height: 40px;
      background-color: #335577;
    }
    .button-label {
      position: absolute;
      left: 8px;
      top: 8px;
      width: 60px;
      height: 20px;
    }
  </style>
</head>
<body>
  <div class="root">
    <button class="button" data-action="button-click">
      <span class="button-label">Run</span>
    </button>
  </div>
</body>
</html>
)html";
    {
        skui::Runtime buttonRuntime(options);
        buttonRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(buttonRuntime.loadDocumentFromString(buttonActionHtml), "button action document should load") && ok;
        int buttonClicks = 0;
        buttonRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Click && event.action == "button-click") {
                ++buttonClicks;
            }
        });
        sendMouse(buttonRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
        sendMouse(buttonRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = expect(buttonClicks == 1, "click should be emitted for data-action button") && ok;
        sendMouse(buttonRuntime, skui::EventType::MouseDoubleClick, 20.0f, 20.0f);
        sendMouse(buttonRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = expect(buttonClicks == 2, "double-click press should also emit a button click") && ok;
    }

    constexpr std::string_view disabledFilterHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: transparent;
    }
    .disabled-button {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 60px;
      height: 40px;
      background-color: #ff0000;
      cursor: pointer;
    }
    .disabled-button:hover {
      background-color: #00ff00;
    }
    .disabled-label {
      position: absolute;
      left: 8px;
      top: 8px;
      width: 44px;
      height: 20px;
    }
    .filter-host {
      position: absolute;
      left: 90px;
      top: 10px;
      width: 40px;
      height: 40px;
      filter: grayscale(100%) brightness(50%);
    }
    .filter-shape {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 20px;
      height: 20px;
      border-radius: 10px;
      background-color: #00ff00;
    }
    .standard-color-filter-host {
      position: absolute;
      left: 90px;
      top: 60px;
      width: 20px;
      height: 20px;
      background-color: #80c040;
      filter: invert(25%) sepia(60%) saturate(180%) hue-rotate(45deg)
              brightness(120%) contrast(80%) opacity(50%);
    }
    .red-blend-filter-host {
      position: absolute;
      left: 10px;
      top: 60px;
      width: 20px;
      height: 20px;
      background-color: #80c040;
      filter: url(#red-blend-filter);
    }
    .invalid-tint-host {
      position: absolute;
      left: 120px;
      top: 60px;
      width: 10px;
      height: 10px;
      background-color: #123456;
      filter: tint(not-a-color);
    }
  </style>
</head>
<body>
  <svg id="filter-definitions" width="0" height="0" style="display: none"></svg>
  <div class="root">
    <button id="disabled-button"
            class="disabled-button"
            data-action="disabled-click"
            disabled="disabled">
      <span class="disabled-label">Disabled</span>
    </button>
    <div class="filter-host">
      <div class="filter-shape"></div>
    </div>
    <div class="standard-color-filter-host"></div>
    <div class="red-blend-filter-host"></div>
    <div class="invalid-tint-host"></div>
  </div>
</body>
</html>
)html";
    skui::RuntimeOptions disabledFilterOptions = options;
    disabledFilterOptions.clearColor = SK_ColorTRANSPARENT;
    skui::Runtime disabledFilterRuntime(disabledFilterOptions);
    disabledFilterRuntime.resize(kWidth, kHeight, 1.0f);
    ok = expect(disabledFilterRuntime.loadDocumentFromString(disabledFilterHtml),
                "disabled filter document should load") && ok;
    ok = expect(disabledFilterRuntime.replaceHtmlById(
                    "filter-definitions",
                    R"html(<svg id="filter-definitions" width="0" height="0" style="display: none">
  <filter id="red-blend-filter" color-interpolation-filters="sRGB">
    <feColorMatrix type="matrix"
                   values="1 0 0 0 0  0 0 0 0 0  0 0 0 0 0  0 0 0 1 0" />
  </filter>
</svg>)html"),
                "inline SVG filter definitions should support runtime replacement") && ok;
    int disabledClicks = 0;
    int disabledPointerEvents = 0;
    disabledFilterRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.action != "disabled-click") {
            return;
        }
        if (event.type == skui::ElementEventType::Click) {
            ++disabledClicks;
        } else if (event.type == skui::ElementEventType::MouseDown ||
                   event.type == skui::ElementEventType::MouseUp) {
            ++disabledPointerEvents;
        }
    });

    uint32_t disabledColor = 0;
    uint32_t disabledHoverColor = 0;
    uint32_t filteredShapeColor = 0;
    uint32_t filteredTransparentColor = 0;
    uint32_t standardFilteredColor = 0;
    uint32_t redBlendFilteredColor = 0;
    uint32_t invalidTintColor = 0;
    ok = renderPixel(disabledFilterRuntime, 65, 45, disabledColor) && ok;
    sendMouse(disabledFilterRuntime, skui::EventType::MouseMove, 20.0f, 20.0f);
    ok = renderPixel(disabledFilterRuntime, 65, 45, disabledHoverColor) && ok;
    ok = renderPixel(disabledFilterRuntime, 100, 20, filteredShapeColor) && ok;
    ok = renderPixel(disabledFilterRuntime, 120, 30, filteredTransparentColor) && ok;
    ok = renderPixel(disabledFilterRuntime, 100, 70, standardFilteredColor) && ok;
    ok = renderPixel(disabledFilterRuntime, 20, 70, redBlendFilteredColor) && ok;
    ok = renderPixel(disabledFilterRuntime, 125, 65, invalidTintColor) && ok;
    const auto colorChannel = [](uint32_t color, unsigned shift) {
        return (color >> shift) & 0xFFu;
    };
    const unsigned disabledRed = colorChannel(disabledColor, 16u);
    const unsigned disabledGreen = colorChannel(disabledColor, 8u);
    const unsigned disabledBlue = colorChannel(disabledColor, 0u);
    ok = expect(disabledRed > 200u && disabledGreen < 50u && disabledBlue < 50u,
                "disabled controls should not apply an implicit visual filter") && ok;
    ok = expect(disabledHoverColor == disabledColor,
                "disabled controls should not enter hover state") && ok;
    ok = expect(colorChannel(filteredShapeColor, 24u) == 255u &&
                    colorChannel(filteredShapeColor, 16u) ==
                        colorChannel(filteredShapeColor, 8u) &&
                    colorChannel(filteredShapeColor, 8u) ==
                        colorChannel(filteredShapeColor, 0u),
                "grayscale and brightness filters should compose across a subtree") && ok;
    ok = expect(colorChannel(filteredTransparentColor, 24u) == 0u,
                "color filters should preserve transparent pixels outside irregular content") && ok;
    ok = expect(colorChannel(standardFilteredColor, 24u) >= 127u &&
                    colorChannel(standardFilteredColor, 24u) <= 128u &&
                    standardFilteredColor != solidColor(0x80, 0xC0, 0x40),
                "standard color filter functions should compose in declaration order") && ok;
    ok = expect(redBlendFilteredColor == solidColor(0x80, 0x00, 0x00),
                "an inline SVG color matrix should multiply image color channels") && ok;
    ok = expect(invalidTintColor == solidColor(0x12, 0x34, 0x56),
                "non-standard tint filters should leave the previous style unchanged") && ok;

    skui::Event disabledDown;
    disabledDown.type = skui::EventType::MouseDown;
    disabledDown.button = skui::MouseButton::Left;
    disabledDown.x = 20.0f;
    disabledDown.y = 20.0f;
    skui::Event disabledUp = disabledDown;
    disabledUp.type = skui::EventType::MouseUp;
    ok = expect(disabledFilterRuntime.handleEvent(disabledDown) &&
                    disabledFilterRuntime.handleEvent(disabledUp),
                "disabled controls should consume pointer input") && ok;
    ok = expect(disabledPointerEvents == 0 && disabledClicks == 0,
                "disabled controls should not dispatch pointer or click events") && ok;

    ok = expect(disabledFilterRuntime.removeAttributeById("disabled-button", "disabled"),
                "removing disabled should re-enable a control") && ok;
    sendMouse(disabledFilterRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
    sendMouse(disabledFilterRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
    ok = expect(disabledPointerEvents == 2 && disabledClicks == 1,
                "re-enabled controls should dispatch pointer and click events") && ok;
    sendMouse(disabledFilterRuntime, skui::EventType::MouseMove, 20.0f, 20.0f);
    sendMouse(disabledFilterRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
    ok = expect(disabledFilterRuntime.setAttributeById(
                    "disabled-button",
                    "disabled",
                    "disabled"),
                "setting disabled should disable a control at runtime") && ok;
    uint32_t runtimeDisabledColor = 0;
    ok = renderPixel(disabledFilterRuntime, 65, 45, runtimeDisabledColor) && ok;
    sendMouse(disabledFilterRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
    ok = expect(runtimeDisabledColor == disabledColor,
                "runtime disabling should immediately clear hover and active styles") && ok;
    ok = expect(disabledPointerEvents == 3 && disabledClicks == 1,
                "runtime disabling during a press should suppress mouse up and click") && ok;

    constexpr std::string_view mouseDownTargetHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 220px;
      height: 120px;
    }
    .panel {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 90px;
      height: 42px;
      background-color: #dddddd;
    }
    .editor {
      position: absolute;
      left: 10px;
      top: 68px;
      width: 150px;
      height: 32px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="panel" class="panel">Panel</div>
    <input id="editor" class="editor" value="">
  </div>
</body>
</html>
)html";
    {
        skui::Runtime mouseDownRuntime(options);
        mouseDownRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(mouseDownRuntime.loadDocumentFromString(mouseDownTargetHtml),
                    "mouse down target document should load") && ok;

        int panelMouseDowns = 0;
        int editorMouseDowns = 0;
        std::string editorValue;
        mouseDownRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Input && event.id == "editor") {
                editorValue = event.value;
                return;
            }
            if (event.type != skui::ElementEventType::MouseDown) {
                return;
            }
            if (event.id == "panel") {
                ++panelMouseDowns;
            } else if (event.id == "editor") {
                ++editorMouseDowns;
            }
        });

        sendMouse(mouseDownRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
        sendMouse(mouseDownRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
        ok = expect(panelMouseDowns == 1,
                    "mouse down should be emitted for non-action hit elements") && ok;

        sendMouse(mouseDownRuntime, skui::EventType::MouseDown, 20.0f, 78.0f);
        sendMouse(mouseDownRuntime, skui::EventType::MouseUp, 20.0f, 78.0f);
        sendText(mouseDownRuntime, "a");
        ok = expect(editorMouseDowns == 1,
                    "mouse down should be emitted for input elements") && ok;
        ok = expect(editorValue == "a",
                    "input should keep focus after mouse down callback") && ok;
    }

#ifdef _WIN32
    {
        skui::Runtime adapterInputRuntime(options);
        adapterInputRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(adapterInputRuntime.loadDocumentFromString(mouseDownTargetHtml),
                    "win32 adapter input document should load") && ok;

        std::string editorValue;
        adapterInputRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Input && event.id == "editor") {
                editorValue = event.value;
            }
        });

        skui::win32::Win32EventAdapter adapter(adapterInputRuntime);
        TestWin32Window window;
        ok = expect(window.hwnd() != nullptr,
                    "win32 adapter input test window should be created") && ok;
        if (window.hwnd()) {
            SetFocus(nullptr);
            const std::optional<LRESULT> downResult =
                adapter.handleMessage(window.hwnd(),
                                      WM_LBUTTONDOWN,
                                      MK_LBUTTON,
                                      MAKELPARAM(20, 78));
            ok = expect(downResult.has_value() && *downResult == 0,
                        "win32 adapter should consume editable mouse down") && ok;
            ok = expect(GetFocus() == window.hwnd(),
                        "editable mouse down should focus the host window") && ok;

            const std::optional<LRESULT> upResult =
                adapter.handleMessage(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(20, 78));
            ok = expect(upResult.has_value() && *upResult == 0,
                        "win32 adapter should consume editable mouse up") && ok;

            const std::optional<LRESULT> charResult =
                adapter.handleMessage(window.hwnd(), WM_CHAR, 'A', 0);
            ok = expect(charResult.has_value() && *charResult == 0 && editorValue == "A",
                        "focused input should consume WM_CHAR and update its value") && ok;
        }
    }

    {
        skui::Runtime adapterRuntime(options);
        adapterRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(adapterRuntime.loadDocumentFromString(html, ""),
                    "win32 adapter action document should load") && ok;

        int mouseDowns = 0;
        int clicks = 0;
        adapterRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
            if (event.action != "tile-click") {
                return;
            }
            if (event.type == skui::ElementEventType::MouseDown) {
                ++mouseDowns;
            } else if (event.type == skui::ElementEventType::Click) {
                ++clicks;
            }
        });

        uint32_t normal = 0;
        uint32_t active = 0;
        ok = renderPixel(adapterRuntime, 20, 20, normal) && ok;
        adapterRuntime.clearDirty();

        int dirtyCallbacks = 0;
        skui::win32::Win32EventAdapter adapter(adapterRuntime);
        adapter.setRuntimeDirtyCallback([&] {
            ++dirtyCallbacks;
        });

        TestWin32Window window;
        ok = expect(window.hwnd() != nullptr, "win32 adapter test window should be created") && ok;
        if (window.hwnd()) {
            SetFocus(nullptr);
            const std::optional<LRESULT> downResult =
                adapter.handleMessage(window.hwnd(),
                                      WM_LBUTTONDOWN,
                                      MK_LBUTTON,
                                      MAKELPARAM(20, 20));
            ok = expect(downResult.has_value() && *downResult == 0,
                        "win32 adapter should consume left button down") && ok;
            ok = expect(mouseDowns == 1,
                        "win32 adapter should emit mouse down for data-action elements") && ok;
            ok = expect(dirtyCallbacks == 1,
                        "win32 adapter mouse down should request a repaint") && ok;
            ok = expect(GetFocus() == window.hwnd(),
                        "win32 adapter mouse down should focus the host window") && ok;
            ok = renderPixel(adapterRuntime, 20, 20, active) && ok;
            ok = expect(normal != active,
                        "win32 adapter mouse down should render the active state") && ok;

            const std::optional<LRESULT> capturedMoveResult =
                adapter.handleMessage(window.hwnd(),
                                      WM_MOUSEMOVE,
                                      MK_LBUTTON,
                                      MAKELPARAM(100, 70));
            ok = expect(capturedMoveResult.has_value() && *capturedMoveResult == 0,
                        "win32 adapter should keep captured mouse moves in the UI") && ok;

            const std::optional<LRESULT> upResult =
                adapter.handleMessage(window.hwnd(), WM_LBUTTONUP, 0, MAKELPARAM(20, 20));
            ok = expect(upResult.has_value() && *upResult == 0,
                        "win32 adapter should consume left button up") && ok;
            ok = expect(clicks == 1,
                        "win32 adapter should emit click after left button up") && ok;

            SetFocus(nullptr);
            const std::optional<LRESULT> passThroughDown =
                adapter.handleMessage(window.hwnd(),
                                      WM_LBUTTONDOWN,
                                      0,
                                      MAKELPARAM(100, 70));
            ok = expect(!passThroughDown.has_value(),
                        "win32 adapter should pass through unconsumed mouse down") && ok;
            ok = expect(GetCapture() != window.hwnd() &&
                            GetFocus() != window.hwnd(),
                        "unconsumed mouse down should not capture or focus the host") && ok;

            const std::optional<LRESULT> passThroughUp =
                adapter.handleMessage(window.hwnd(),
                                      WM_LBUTTONUP,
                                      0,
                                      MAKELPARAM(100, 70));
            ok = expect(!passThroughUp.has_value(),
                        "win32 adapter should pass through unconsumed mouse up") && ok;

            const std::optional<LRESULT> passThroughWheel =
                adapter.handleMessage(window.hwnd(),
                                      WM_MOUSEWHEEL,
                                      MAKEWPARAM(0, WHEEL_DELTA),
                                      MAKELPARAM(100, 70));
            ok = expect(!passThroughWheel.has_value(),
                        "win32 adapter should pass through unconsumed mouse wheel") && ok;

            const std::optional<LRESULT> passThroughKeyDown =
                adapter.handleMessage(window.hwnd(), WM_KEYDOWN, VK_F1, 0);
            ok = expect(!passThroughKeyDown.has_value(),
                        "win32 adapter should pass through unconsumed key down") && ok;
            const std::optional<LRESULT> passThroughKeyUp =
                adapter.handleMessage(window.hwnd(), WM_KEYUP, VK_F1, 0);
            ok = expect(!passThroughKeyUp.has_value(),
                        "win32 adapter should pass through key up") && ok;
        }
    }

    {
        constexpr std::string_view keyboardHtml = R"html(
<html><body>
  <input id="editor" style="width:80px;height:24px" value="abc">
</body></html>
)html";
        skui::Runtime keyboardRuntime(options);
        keyboardRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(keyboardRuntime.loadDocumentFromString(keyboardHtml, ""),
                    "win32 adapter keyboard document should load") && ok;
        skui::win32::Win32EventAdapter keyboardAdapter(keyboardRuntime);
        TestWin32Window window;
        ok = expect(window.hwnd() != nullptr,
                    "win32 adapter keyboard test window should be created") && ok;
        if (window.hwnd()) {
            const std::optional<LRESULT> focusResult =
                keyboardAdapter.handleMessage(window.hwnd(),
                                              WM_LBUTTONDOWN,
                                              MK_LBUTTON,
                                              MAKELPARAM(10, 10));
            ok = expect(focusResult.has_value() && *focusResult == 0,
                        "win32 adapter should focus editable controls") && ok;
            (void)keyboardAdapter.handleMessage(window.hwnd(),
                                                WM_LBUTTONUP,
                                                0,
                                                MAKELPARAM(10, 10));
            const std::optional<LRESULT> imeStartResult =
                keyboardAdapter.handleMessage(window.hwnd(),
                                              WM_IME_STARTCOMPOSITION,
                                              0,
                                              0);
            ok = expect(!imeStartResult.has_value(),
                        "win32 adapter should pass through IME start") && ok;
            const std::optional<LRESULT> composingKeyDownResult =
                keyboardAdapter.handleMessage(window.hwnd(),
                                              WM_KEYDOWN,
                                              VK_LEFT,
                                              0);
            ok = expect(!composingKeyDownResult.has_value(),
                        "win32 adapter should pass composing key down to the IME") && ok;
            const std::optional<LRESULT> composingKeyUpResult =
                keyboardAdapter.handleMessage(window.hwnd(),
                                              WM_KEYUP,
                                              VK_LEFT,
                                              0);
            ok = expect(!composingKeyUpResult.has_value(),
                        "win32 adapter should pass composing key up to the IME") && ok;
            const auto before = keyboardRuntime.editingCaretRect();
            sendIme(keyboardRuntime, skui::EventType::ImeComposition, "ssssss");
            const auto during = keyboardRuntime.editingCaretRect();
            const auto cancelled =
                keyboardAdapter.handleMessage(window.hwnd(), WM_IME_COMPOSITION, 0, 0);
            const auto after = keyboardRuntime.editingCaretRect();
            ok = expect(cancelled.has_value() && before && during && after &&
                            during->x > before->x && after->x == before->x,
                        "cancel without IME end should clear preedit immediately") && ok;
            (void)keyboardAdapter.handleMessage(window.hwnd(),
                                                WM_IME_ENDCOMPOSITION,
                                                0,
                                                0);
            const std::optional<LRESULT> keyDownResult =
                keyboardAdapter.handleMessage(window.hwnd(), WM_KEYDOWN, VK_LEFT, 0);
            ok = expect(keyDownResult.has_value() && *keyDownResult == 0,
                        "win32 adapter should consume editable key down") && ok;
            const std::optional<LRESULT> keyUpResult =
                keyboardAdapter.handleMessage(window.hwnd(), WM_KEYUP, VK_LEFT, 0);
            ok = expect(keyUpResult.has_value() && *keyUpResult == 0,
                        "win32 adapter should keep key up paired with consumed key down") && ok;
        }
    }
#endif

    constexpr std::string_view pointerEventsHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html {
      width: 100%;
      height: 100%;
    }
    body {
      width: 100%;
      height: 100%;
      margin: 0;
    }
    .base {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 100px;
      height: 60px;
      background-color: #112233;
    }
    .base:hover {
      background-color: #445566;
    }
    .overlay {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 100px;
      height: 60px;
      pointer-events: none;
      background-color: rgba(255,255,255,0);
    }
  </style>
</head>
<body>
  <div id="base" class="base" data-action="base-click"></div>
  <div class="overlay"></div>
</body>
</html>
)html";
    skui::Runtime pointerEventsRuntime(options);
    pointerEventsRuntime.resize(kWidth, kHeight, 1.0f);
    if (!pointerEventsRuntime.loadDocumentFromString(pointerEventsHtml, "")) {
        std::cerr << "pointer-events load failed: " << pointerEventsRuntime.lastError() << "\n";
        return 1;
    }
    int pointerEventsClicks = 0;
    pointerEventsRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Click && event.action == "base-click") {
            ++pointerEventsClicks;
        }
    });
    uint32_t pointerEventsNormal = 0;
    uint32_t pointerEventsHover = 0;
    ok = renderPixel(pointerEventsRuntime, 20, 20, pointerEventsNormal) && ok;
    sendMouse(pointerEventsRuntime, skui::EventType::MouseMove, 20.0f, 20.0f);
    ok = renderPixel(pointerEventsRuntime, 20, 20, pointerEventsHover) && ok;
    sendMouse(pointerEventsRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
    sendMouse(pointerEventsRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
    ok = expect(pointerEventsNormal != pointerEventsHover, "pointer-events:none overlay should not block hover") && ok;
    ok = expect(pointerEventsClicks == 1, "pointer-events:none overlay should not block click") && ok;

    constexpr std::string_view pointerPassThroughHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .screen {
      position: relative;
      width: 160px;
      height: 100px;
      background-color: transparent;
    }
    .button {
      position: absolute;
      left: 20px;
      top: 20px;
      width: 60px;
      height: 30px;
      background-color: #123456;
      cursor: pointer;
    }
    .decor {
      position: absolute;
      right: 10px;
      top: 10px;
      width: 30px;
      height: 30px;
      background-color: rgba(255,255,255,0);
    }
  </style>
</head>
<body>
  <div class="screen">
    <div id="button" class="button" data-action="button-click"></div>
    <div id="decor" class="decor"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime pointerPassThroughRuntime(options);
    pointerPassThroughRuntime.resize(kWidth, kHeight, 1.0f);
    if (!pointerPassThroughRuntime.loadDocumentFromString(pointerPassThroughHtml, "")) {
        std::cerr << "pointer pass-through load failed: "
                  << pointerPassThroughRuntime.lastError() << "\n";
        return 1;
    }
    int passThroughClicks = 0;
    int passThroughWheelEvents = 0;
    float passThroughWheelDelta = 0.0f;
    pointerPassThroughRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Click && event.action == "button-click") {
            ++passThroughClicks;
        } else if (event.type == skui::ElementEventType::MouseWheel &&
                   event.action == "button-click") {
            ++passThroughWheelEvents;
            passThroughWheelDelta = event.wheelDelta;
        }
    });
    skui::Event passThroughDown;
    passThroughDown.type = skui::EventType::MouseDown;
    passThroughDown.button = skui::MouseButton::Left;
    passThroughDown.x = 120.0f;
    passThroughDown.y = 80.0f;
    ok = expect(!pointerPassThroughRuntime.handleEvent(passThroughDown),
                "transparent non-interactive area should not consume mouse down") && ok;

    skui::Event passThroughUp = passThroughDown;
    passThroughUp.type = skui::EventType::MouseUp;
    ok = expect(!pointerPassThroughRuntime.handleEvent(passThroughUp),
                "transparent non-interactive area should not consume mouse up") && ok;

    skui::Event decorDown = passThroughDown;
    decorDown.x = 140.0f;
    decorDown.y = 20.0f;
    ok = expect(!pointerPassThroughRuntime.handleEvent(decorDown),
                "non-interactive decorative element should not consume mouse down") && ok;
    skui::Event decorUp = decorDown;
    decorUp.type = skui::EventType::MouseUp;
    ok = expect(!pointerPassThroughRuntime.handleEvent(decorUp),
                "non-interactive decorative element should not consume mouse up") && ok;

    skui::Event buttonDown = passThroughDown;
    buttonDown.x = 30.0f;
    buttonDown.y = 30.0f;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonDown),
                "data-action element should consume mouse down") && ok;
    skui::Event buttonUp = buttonDown;
    buttonUp.type = skui::EventType::MouseUp;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonUp),
                "data-action element should consume mouse up") && ok;
    ok = expect(passThroughClicks == 1,
                "data-action element should still emit click") && ok;

    skui::Event passThroughWheel;
    passThroughWheel.type = skui::EventType::MouseWheel;
    passThroughWheel.wheelDelta = -120.0f;
    passThroughWheel.x = 120.0f;
    passThroughWheel.y = 80.0f;
    ok = expect(!pointerPassThroughRuntime.handleEvent(passThroughWheel),
                "transparent non-interactive area should not consume mouse wheel") && ok;
    skui::Event decorWheel = passThroughWheel;
    decorWheel.x = 140.0f;
    decorWheel.y = 20.0f;
    ok = expect(!pointerPassThroughRuntime.handleEvent(decorWheel),
                "non-interactive decorative element should not consume mouse wheel") && ok;
    skui::Event buttonWheel = passThroughWheel;
    buttonWheel.x = 30.0f;
    buttonWheel.y = 30.0f;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonWheel),
                "data-action element should consume mouse wheel without scrolling") && ok;
    ok = expect(passThroughWheelEvents == 1,
                "data-action element should receive mouse wheel events") && ok;
    ok = expect(passThroughWheelDelta == -120.0f,
                "mouse wheel element event should preserve wheel delta") && ok;

    ok = expect(pointerPassThroughRuntime.setConsumesEventsById("button", false),
                "setConsumesEventsById should disable pointer events at runtime") && ok;
    ok = expect(!pointerPassThroughRuntime.handleEvent(buttonDown),
                "runtime-disabled pointer events should not consume mouse down") && ok;
    ok = expect(!pointerPassThroughRuntime.handleEvent(buttonUp),
                "runtime-disabled pointer events should not consume mouse up") && ok;
    ok = expect(!pointerPassThroughRuntime.handleEvent(buttonWheel),
                "runtime-disabled pointer events should not consume mouse wheel") && ok;
    ok = expect(passThroughClicks == 1,
                "runtime-disabled pointer events should not emit click") && ok;
    ok = expect(passThroughWheelEvents == 1,
                "runtime-disabled pointer events should not emit mouse wheel") && ok;

    ok = expect(pointerPassThroughRuntime.setConsumesEventsById("button", true),
                "setConsumesEventsById should restore pointer events at runtime") && ok;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonDown),
                "runtime-restored pointer events should consume mouse down") && ok;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonUp),
                "runtime-restored pointer events should consume mouse up") && ok;
    ok = expect(pointerPassThroughRuntime.handleEvent(buttonWheel),
                "runtime-restored pointer events should consume mouse wheel") && ok;
    ok = expect(passThroughClicks == 2,
                "runtime-restored pointer events should emit click") && ok;
    ok = expect(passThroughWheelEvents == 2,
                "runtime-restored pointer events should emit mouse wheel") && ok;

    constexpr std::string_view visibleOverflowActionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body {
      width: 100%;
      height: 100%;
      margin: 0;
      background-color: #000000;
    }
    .parent {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 70px;
      height: 35px;
      overflow: visible;
      background-color: #222222;
    }
    .clipped-parent {
      left: 90px;
      overflow: hidden;
    }
    .action {
      position: absolute;
      left: 10px;
      top: 50px;
      width: 45px;
      height: 24px;
      background-color: #00aa99;
    }
  </style>
</head>
<body>
  <div class="parent">
    <div id="visible-overflow-action" class="action" data-action="visible-overflow"></div>
  </div>
  <div class="parent clipped-parent">
    <div id="hidden-overflow-action" class="action" data-action="hidden-overflow"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime visibleOverflowActionRuntime(options);
    visibleOverflowActionRuntime.resize(kWidth, kHeight, 1.0f);
    if (!visibleOverflowActionRuntime.loadDocumentFromString(
            visibleOverflowActionHtml,
            "")) {
        std::cerr << "visible overflow action load failed: "
                  << visibleOverflowActionRuntime.lastError() << "\n";
        return 1;
    }
    int visibleOverflowClicks = 0;
    int hiddenOverflowClicks = 0;
    visibleOverflowActionRuntime.setElementEventCallback(
        [&](const skui::ElementEvent& event) {
            if (event.type != skui::ElementEventType::Click) {
                return;
            }
            if (event.action == "visible-overflow") {
                ++visibleOverflowClicks;
            } else if (event.action == "hidden-overflow") {
                ++hiddenOverflowClicks;
            }
        });
    sendMouse(visibleOverflowActionRuntime,
              skui::EventType::MouseDown,
              35.0f,
              72.0f);
    sendMouse(visibleOverflowActionRuntime,
              skui::EventType::MouseUp,
              35.0f,
              72.0f);
    sendMouse(visibleOverflowActionRuntime,
              skui::EventType::MouseDown,
              115.0f,
              72.0f);
    sendMouse(visibleOverflowActionRuntime,
              skui::EventType::MouseUp,
              115.0f,
              72.0f);
    ok = expect(visibleOverflowClicks == 1,
                "absolutely positioned actions outside visible overflow parents should click") &&
         ok;
    ok = expect(hiddenOverflowClicks == 0,
                "hidden overflow parents should still clip child hit testing") &&
         ok;

    constexpr std::string_view selectorHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .box {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 60px;
      height: 50px;
    }
    .box .inner {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 30px;
      height: 30px;
      background-color: #112233;
    }
    .inner {
      background-color: #334455;
    }
    .box > .inner:hover {
      background-color: #556677;
    }
    .inner[data-state=selected] {
      background-color: #778899;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="box">
      <div id="inner" class="inner"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime selectorRuntime(options);
    selectorRuntime.resize(kWidth, kHeight, 1.0f);
    if (!selectorRuntime.loadDocumentFromString(selectorHtml, "")) {
        std::cerr << "selector load failed: " << selectorRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t selectorNormal = 0;
    uint32_t selectorHover = 0;
    uint32_t selectorAttribute = 0;
    uint32_t selectorInline = 0;
    ok = renderPixel(selectorRuntime, 20, 20, selectorNormal) && ok;
    sendMouse(selectorRuntime, skui::EventType::MouseMove, 20.0f, 20.0f);
    ok = renderPixel(selectorRuntime, 20, 20, selectorHover) && ok;
    sendMouse(selectorRuntime, skui::EventType::MouseLeave, 0.0f, 0.0f);
    ok = selectorRuntime.setAttributeById("inner", "data-state", "selected") && ok;
    ok = renderPixel(selectorRuntime, 20, 20, selectorAttribute) && ok;
    ok = selectorRuntime.setStyleById("inner", "background-color: #abcdef") && ok;
    ok = renderPixel(selectorRuntime, 20, 20, selectorInline) && ok;

    ok = expect(selectorNormal == solidColor(0x11, 0x22, 0x33), "descendant selector specificity should beat later class rule") && ok;
    ok = expect(selectorHover == solidColor(0x55, 0x66, 0x77), "child selector with :hover should apply") && ok;
    ok = expect(selectorAttribute == solidColor(0x77, 0x88, 0x99), "attribute selector should apply after setAttributeById") && ok;
    ok = expect(selectorInline == solidColor(0xAB, 0xCD, 0xEF), "setStyleById should update inline style") && ok;

    constexpr std::string_view unchangedMutationHtml = R"html(
<!doctype html>
<html>
<body>
  <div id="unchanged-style" style="width: 20px; height: 20px;"></div>
  <div id="unchanged-text">same text</div>
  <div id="unchanged-attribute" data-state="same"></div>
  <div id="unchanged-visible" style="display: flex"></div>
  <div id="unchanged-events" style="pointer-events: auto"></div>
</body>
</html>
)html";
    skui::Runtime unchangedMutationRuntime(options);
    unchangedMutationRuntime.resize(kWidth, kHeight, 1.0f);
    if (!unchangedMutationRuntime.loadDocumentFromString(
            unchangedMutationHtml, "")) {
        std::cerr << "unchanged mutation load failed: "
                  << unchangedMutationRuntime.lastError() << "\n";
        return 1;
    }

    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.setStyleById(
                    "unchanged-style", "width: 20px; height: 20px;") &&
                    !unchangedMutationRuntime.dirty(),
                "setting the same inline style should not dirty layout") && ok;
    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.setTextById(
                    "unchanged-text", "same text") &&
                    !unchangedMutationRuntime.dirty(),
                "setting the same text should not dirty layout") && ok;
    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.setAttributeById(
                    "unchanged-attribute", "data-state", "same") &&
                    !unchangedMutationRuntime.dirty(),
                "setting the same attribute should not dirty layout") && ok;
    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.setVisibleById(
                    "unchanged-visible", true) &&
                    !unchangedMutationRuntime.dirty(),
                "setting the same visibility should not dirty layout") && ok;
    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.setConsumesEventsById(
                    "unchanged-events", true) &&
                    !unchangedMutationRuntime.dirty(),
                "setting the same pointer event behavior should not dirty layout") && ok;
    unchangedMutationRuntime.clearDirty();
    ok = expect(unchangedMutationRuntime.applyUpdates(
                    {{{"unchanged-style",
                       "width: 20px; height: 20px;"}},
                     {{"unchanged-text", "same text"}},
                     {{"unchanged-attribute", "data-state", "same"}}}) &&
                    !unchangedMutationRuntime.dirty(),
                "a batch containing only unchanged values should not dirty layout") && ok;

    constexpr std::string_view importantHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #010203;
    }
    .probe {
      position: absolute;
      top: 5px;
      width: 20px;
      height: 20px;
    }
    .stylesheet-important {
      left: 5px;
      background-color: #112233 !important;
    }
    #stylesheet-important {
      background-color: #445566;
    }
    .inline-important {
      left: 30px;
      background-color: #112233 !important;
    }
    .same-block {
      left: 55px;
      background-color: #112233 !important;
      background-color: #445566;
      background-color: #778899 !important;
    }
    .important-parent {
      left: 80px;
      background-color: #112233;
    }
    .important-parent > * {
      width: 20px;
      height: 20px;
      background-color: #ff0000;
      visibility: hidden !important;
    }
    #important-child {
      visibility: visible;
    }
    .opacity-important {
      left: 105px;
      background-color: #ff0000;
      opacity: 0 !important;
    }
    #opacity-important {
      opacity: 1;
    }
    .important-order {
      left: 5px;
      top: 35px;
      background-color: #112233 !important;
    }
    #important-order {
      background-color: #445566 !important;
    }
    .important-order {
      background-color: #778899 !important;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="stylesheet-important" class="probe stylesheet-important"
         style="background-color: #445566"></div>
    <div id="inline-important" class="probe inline-important"
         style="background-color: #445566 ! IMPORTANT"></div>
    <div class="probe same-block"></div>
    <div class="probe important-parent"><div id="important-child"></div></div>
    <div id="opacity-important" class="probe opacity-important"></div>
    <div id="important-order" class="probe important-order"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime importantRuntime(options);
    importantRuntime.resize(kWidth, kHeight, 1.0f);
    if (!importantRuntime.loadDocumentFromString(importantHtml, "")) {
        std::cerr << "important load failed: " << importantRuntime.lastError()
                  << "\n";
        return 1;
    }

    uint32_t stylesheetImportant = 0;
    uint32_t inlineImportant = 0;
    uint32_t sameBlockImportant = 0;
    uint32_t hiddenImportant = 0;
    uint32_t opacityImportant = 0;
    uint32_t importantOrder = 0;
    ok = renderPixel(importantRuntime, 15, 15, stylesheetImportant) && ok;
    ok = renderPixel(importantRuntime, 40, 15, inlineImportant) && ok;
    ok = renderPixel(importantRuntime, 65, 15, sameBlockImportant) && ok;
    ok = renderPixel(importantRuntime, 90, 15, hiddenImportant) && ok;
    ok = renderPixel(importantRuntime, 115, 15, opacityImportant) && ok;
    ok = renderPixel(importantRuntime, 15, 45, importantOrder) && ok;

    ok = expect(stylesheetImportant == solidColor(0x11, 0x22, 0x33),
                "stylesheet important should beat normal id and inline declarations") && ok;
    ok = expect(inlineImportant == solidColor(0x44, 0x55, 0x66),
                "inline important should beat stylesheet important") && ok;
    ok = expect(sameBlockImportant == solidColor(0x77, 0x88, 0x99),
                "later important declarations should replace earlier ones") && ok;
    ok = expect(hiddenImportant == solidColor(0x11, 0x22, 0x33),
                "important should work with child and universal selectors") && ok;
    ok = expect(opacityImportant == solidColor(0x01, 0x02, 0x03),
                "important should protect numeric declarations") && ok;
    ok = expect(importantOrder == solidColor(0x44, 0x55, 0x66),
                "important declarations should retain selector specificity") && ok;

    ok = expect(importantRuntime.setStyleById(
                    "inline-important",
                    "background-color: #abcdef !important; "
                    "background-color: #123456"),
                "setStyleById should accept important declarations") && ok;
    ok = renderPixel(importantRuntime, 40, 15, inlineImportant) && ok;
    ok = expect(inlineImportant == solidColor(0xAB, 0xCD, 0xEF),
                "runtime inline important should beat a later normal declaration") && ok;

    const std::filesystem::path stylesheetFixtureDir =
        std::filesystem::temp_directory_path() / "skui_external_stylesheet";
    std::error_code stylesheetEc;
    std::filesystem::remove_all(stylesheetFixtureDir, stylesheetEc);
    std::filesystem::create_directories(stylesheetFixtureDir, stylesheetEc);
    ok = expect(!stylesheetEc, "external stylesheet fixture directory should be created") && ok;
    ok = expect(writeTextFixture(
                    stylesheetFixtureDir / "head.css",
                    ".external-box { background-color: #123456; }\n"
                    "@keyframes externalFade { 0% { opacity: 1; } 100% { opacity: 0.25; } }\n"),
                "head stylesheet fixture should be written") && ok;
    ok = expect(writeTextFixture(
                    stylesheetFixtureDir / "body.css",
                    ".external-box { background-color: #654321; }\n"),
                "body stylesheet fixture should be written") && ok;

    constexpr std::string_view externalStylesheetHtml = R"html(
<!doctype html>
<html>
<head>
  <link rel="stylesheet" href="head.css">
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .external-box {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 40px;
      height: 40px;
    }
  </style>
</head>
<body>
  <div class="root">
    <link rel="stylesheet" href="body.css">
    <div class="external-box"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime externalStylesheetRuntime(options);
    externalStylesheetRuntime.resize(kWidth, kHeight, 1.0f);
    if (!externalStylesheetRuntime.loadDocumentFromString(
            externalStylesheetHtml,
            utf8PathText(stylesheetFixtureDir))) {
        std::cerr << "external stylesheet load failed: "
                  << externalStylesheetRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t externalStylesheetPixel = 0;
    ok = renderPixel(externalStylesheetRuntime, 20, 20, externalStylesheetPixel) && ok;
    ok = expect(externalStylesheetPixel == solidColor(0x65, 0x43, 0x21),
                "external stylesheets should load relative to basePath and follow document order") && ok;
    std::filesystem::remove_all(stylesheetFixtureDir, stylesheetEc);

    constexpr std::string_view textOverflowHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .button {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 110px;
      height: 44px;
      background-color: #112233;
      flex-direction: row;
      align-items: center;
      justify-content: center;
    }
    .label {
      width: 80px;
      height: 1px;
      color: #ffffff;
      font-size: 24px;
      font-weight: bold;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="button">
      <span class="label">TEXT</span>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime textOverflowRuntime(options);
    textOverflowRuntime.resize(kWidth, kHeight, 1.0f);
    if (!textOverflowRuntime.loadDocumentFromString(textOverflowHtml, "")) {
        std::cerr << "text overflow load failed: " << textOverflowRuntime.lastError() << "\n";
        return 1;
    }

    std::vector<uint32_t> textOverflowPixels;
    ok = renderPixels(textOverflowRuntime, textOverflowPixels) && ok;
    ok = expect(countBrightPixels(textOverflowPixels, 20, 12, 120, 30) > 20,
                "ordinary text should not be clipped by its own layout box") && ok;

    constexpr std::string_view paddingHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .label {
      position: absolute;
      left: 10px;
      top: 10px;
      width: auto;
      padding: 10px;
      background-color: #ff0000;
      color: #ffffff;
      font-size: 10px;
    }
    .percent-label {
      position: absolute;
      left: 60px;
      top: 10px;
      width: 60px;
      height: 40px;
      padding-left: 10%;
      background-color: #008000;
      color: #ffffff;
      font-size: 20px;
    }
  </style>
</head>
<body>
  <div class="root">
    <label class="label">X</label>
    <label class="percent-label">XX</label>
  </div>
</body>
</html>
)html";

    skui::Runtime paddingRuntime(options);
    paddingRuntime.resize(kWidth, kHeight, 1.0f);
    if (!paddingRuntime.loadDocumentFromString(paddingHtml, "")) {
        std::cerr << "padding load failed: " << paddingRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t paddingRight = 0;
    uint32_t paddingBottom = 0;
    ok = renderPixel(paddingRuntime, 30, 15, paddingRight) && ok;
    ok = renderPixel(paddingRuntime, 15, 35, paddingBottom) && ok;
    ok = expect(paddingRight == solidColor(0xFF, 0x00, 0x00),
                "auto-sized text label should include horizontal padding in its layout box") && ok;
    ok = expect(paddingBottom == solidColor(0xFF, 0x00, 0x00),
                "auto-sized text label should include vertical padding in its layout box") && ok;
    std::vector<uint32_t> paddingPixels;
    ok = renderPixels(paddingRuntime, paddingPixels) && ok;
    ok = expect(countBrightPixels(paddingPixels, 60, 10, 72, 50) == 0,
                "percentage padding should offset text inside the label content box") && ok;

    constexpr std::string_view fontShorthandHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
      color: #ffffff;
      font: 13px "Microsoft YaHei", "Segoe UI", sans-serif;
    }
    .label {
      position: absolute;
      left: 8px;
      top: 8px;
      width: auto;
      background-color: #204060;
    }
    input {
      position: absolute;
      left: 8px;
      top: 38px;
      width: 120px;
      height: 26px;
      padding: 2px 4px;
      border: 0;
      background-color: #202020;
      color: #ffffff;
      font: inherit;
    }
  </style>
</head>
<body>
  <div class="root">
    <label class="label">DomDownTool</label>
    <input value="Search place">
  </div>
</body>
</html>
)html";

    constexpr std::string_view explicitFontHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
      color: #ffffff;
      font-size: 13px;
      font-weight: normal;
      line-height: normal;
      font-family: "Microsoft YaHei", "Segoe UI", sans-serif;
    }
    .label {
      position: absolute;
      left: 8px;
      top: 8px;
      width: auto;
      background-color: #204060;
    }
    input {
      position: absolute;
      left: 8px;
      top: 38px;
      width: 120px;
      height: 26px;
      padding: 2px 4px;
      border: 0;
      background-color: #202020;
      color: #ffffff;
      font-size: 13px;
      font-weight: normal;
      line-height: normal;
      font-family: Consolas, monospace;
      font-family: inherit;
    }
  </style>
</head>
<body>
  <div class="root">
    <label class="label">DomDownTool</label>
    <input value="Search place">
  </div>
</body>
</html>
)html";

    skui::Runtime fontShorthandRuntime(options);
    skui::Runtime explicitFontRuntime(options);
    fontShorthandRuntime.resize(kWidth, kHeight, 1.0f);
    explicitFontRuntime.resize(kWidth, kHeight, 1.0f);
    if (!fontShorthandRuntime.loadDocumentFromString(fontShorthandHtml, "") ||
        !explicitFontRuntime.loadDocumentFromString(explicitFontHtml, "")) {
        std::cerr << "font shorthand load failed: "
                  << fontShorthandRuntime.lastError() << " / "
                  << explicitFontRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> fontShorthandPixels;
    std::vector<uint32_t> explicitFontPixels;
    ok = renderPixels(fontShorthandRuntime, fontShorthandPixels) && ok;
    ok = renderPixels(explicitFontRuntime, explicitFontPixels) && ok;
    ok = expect(fontShorthandPixels == explicitFontPixels,
                "font shorthand and font:inherit should match equivalent longhand styles") && ok;

    constexpr std::string_view fontFamilyHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    #font-family-label {
      width: 100px;
      color: #ffffff;
      font-size: 18px;
      font-family: Arial, sans-serif;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable id="font-family-label">iiiiiiiiMMMM</selectable>
  </div>
</body>
</html>
)html";

    skui::Runtime fontFamilyRuntime(options);
    fontFamilyRuntime.resize(kWidth, kHeight, 1.0f);
    if (!fontFamilyRuntime.loadDocumentFromString(fontFamilyHtml, "")) {
        std::cerr << "font family load failed: "
                  << fontFamilyRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> arialFontPixels;
    std::vector<uint32_t> monospaceFontPixels;
    ok = renderPixels(fontFamilyRuntime, arialFontPixels) && ok;
    ok = expect(countBrightPixels(arialFontPixels, 0, 24, 110, 54) == 0,
                "Arial fixture should fit on one line before font-family changes") && ok;
    ok = expect(fontFamilyRuntime.setStyleById(
                    "font-family-label", "font-family: Consolas, monospace;"),
                "font-family should update through inline styles") && ok;
    ok = renderPixels(fontFamilyRuntime, monospaceFontPixels) && ok;
    ok = expect(arialFontPixels != monospaceFontPixels &&
                    countBrightPixels(monospaceFontPixels, 0, 24, 110, 54) > 0,
                "font-family should change text measurement, wrapping, and rendering") && ok;

    constexpr std::string_view flexTextTrailingSpaceHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .brand {
      display: flex;
      gap: 8px;
      color: #ffffff;
      font: bold 16px "Microsoft YaHei", sans-serif;
      white-space: nowrap;
    }
    .brand span {
      color: #a0a0a0;
      font-size: 11px;
      font-weight: normal;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="brand">DomDownTool <span>Preview</span></div>
  </div>
</body>
</html>
)html";

    std::string flexTextNoTrailingSpaceHtml(flexTextTrailingSpaceHtml);
    const size_t flexTextBoundarySpace =
        flexTextNoTrailingSpaceHtml.find("DomDownTool <span>");
    if (flexTextBoundarySpace == std::string::npos) {
        std::cerr << "flex text whitespace fixture is invalid\n";
        return 1;
    }
    flexTextNoTrailingSpaceHtml.erase(
        flexTextBoundarySpace + std::string_view("DomDownTool").size(),
        1);

    skui::Runtime flexTextTrailingSpaceRuntime(options);
    skui::Runtime flexTextNoTrailingSpaceRuntime(options);
    flexTextTrailingSpaceRuntime.resize(kWidth, kHeight, 1.0f);
    flexTextNoTrailingSpaceRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexTextTrailingSpaceRuntime.loadDocumentFromString(
            flexTextTrailingSpaceHtml,
            "") ||
        !flexTextNoTrailingSpaceRuntime.loadDocumentFromString(
            flexTextNoTrailingSpaceHtml,
            "")) {
        std::cerr << "flex text whitespace load failed: "
                  << flexTextTrailingSpaceRuntime.lastError() << " / "
                  << flexTextNoTrailingSpaceRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> flexTextTrailingSpacePixels;
    std::vector<uint32_t> flexTextNoTrailingSpacePixels;
    ok = renderPixels(
             flexTextTrailingSpaceRuntime,
             flexTextTrailingSpacePixels) &&
         ok;
    ok = renderPixels(
             flexTextNoTrailingSpaceRuntime,
             flexTextNoTrailingSpacePixels) &&
         ok;
    ok = expect(
             flexTextTrailingSpacePixels == flexTextNoTrailingSpacePixels,
             "anonymous flex text items should discard boundary whitespace") &&
         ok;

    constexpr std::string_view flexWhitespaceOnlyHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      display: flex;
      gap: 8px;
      width: 140px;
      height: 90px;
      background-color: #000000;
      color: #ffffff;
    }
  </style>
</head>
<body>
  <div class="root"><span>A</span> <span>B</span></div>
</body>
</html>
)html";

    skui::Runtime flexWhitespaceOnlyRuntime(options);
    flexWhitespaceOnlyRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexWhitespaceOnlyRuntime.loadDocumentFromString(
            flexWhitespaceOnlyHtml,
            "")) {
        std::cerr << "flex whitespace-only load failed: "
                  << flexWhitespaceOnlyRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> flexWhitespaceOnlyPixels;
    ok = renderPixels(
             flexWhitespaceOnlyRuntime,
             flexWhitespaceOnlyPixels) &&
         expect(countBrightPixels(
                    flexWhitespaceOnlyPixels,
                    0,
                    0,
                    kWidth,
                    kHeight) > 0,
                "whitespace-only anonymous flex items should be skipped") &&
         ok;

    constexpr std::string_view autoHeightSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 100px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 70px;
      padding: 5px;
      background-color: #ff0000;
    }
    selectable {
      font-size: 14px;
      color: #ffffff;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="card">
      <selectable>alpha beta gamma delta</selectable>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime autoHeightSelectableRuntime(options);
    autoHeightSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!autoHeightSelectableRuntime.loadDocumentFromString(
            autoHeightSelectableHtml,
            "")) {
        std::cerr << "auto-height selectable load failed: "
                  << autoHeightSelectableRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t wrappedCardBottom = 0;
    ok = renderPixel(
             autoHeightSelectableRuntime,
             7,
             70,
             wrappedCardBottom) &&
         ok;
    ok = expect(
             wrappedCardBottom == solidColor(0xFF, 0x00, 0x00),
             "wrapped selectable text should expand its auto-height parent") &&
         ok;

    constexpr std::string_view emptyLineSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 100px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 100px;
      padding: 5px;
      background-color: #ff0000;
    }
    selectable {
      font-size: 14px;
      color: #ffffff;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="card">
      <selectable value="first&#10;&#10;second"></selectable>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime emptyLineSelectableRuntime(options);
    emptyLineSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!emptyLineSelectableRuntime.loadDocumentFromString(
            emptyLineSelectableHtml,
            "")) {
        std::cerr << "empty-line selectable load failed: "
                  << emptyLineSelectableRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t emptyLineCardBottom = 0;
    ok = renderPixel(
             emptyLineSelectableRuntime,
             7,
             65,
             emptyLineCardBottom) &&
         ok;
    ok = expect(
             emptyLineCardBottom == solidColor(0xFF, 0x00, 0x00),
             "empty selectable lines should expand the auto-height parent") &&
         ok;

    constexpr std::string_view siblingWrappedTextHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 140px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 92px;
      padding: 5px;
      background-color: #112233;
    }
    .title {
      display: block;
      position: relative;
      margin-bottom: 5px;
      background-color: #ff0000;
      color: #ffffff;
      font-size: 16px;
      font-weight: bold;
    }
    .body {
      display: block;
      position: relative;
      background-color: #0000ff;
      color: #ffffff;
      font-size: 14px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="card">
      <selectable class="title">Visible card</selectable>
      <selectable class="body">This block uses display none.</selectable>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime siblingWrappedTextRuntime(options);
    constexpr int siblingWrappedTextWidth = 180;
    constexpr int siblingWrappedTextHeight = 140;
    siblingWrappedTextRuntime.resize(
        siblingWrappedTextWidth,
        siblingWrappedTextHeight,
        1.0f);
    if (!siblingWrappedTextRuntime.loadDocumentFromString(
            siblingWrappedTextHtml,
            "")) {
        std::cerr << "sibling wrapped text load failed: "
                  << siblingWrappedTextRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t wrappedTitleSecondLine = 0;
    uint32_t wrappedBodyStart = 0;
    ok = renderPixelAt(
             siblingWrappedTextRuntime,
             siblingWrappedTextWidth,
             siblingWrappedTextHeight,
             80,
             40,
             wrappedTitleSecondLine) &&
         ok;
    ok = renderPixelAt(
             siblingWrappedTextRuntime,
             siblingWrappedTextWidth,
             siblingWrappedTextHeight,
             80,
             65,
             wrappedBodyStart) &&
         ok;
    ok = expect(
             wrappedTitleSecondLine == solidColor(0xFF, 0x00, 0x00),
             "wrapped title should reserve its second line before the next text node") &&
         ok;
    ok = expect(
             wrappedBodyStart == solidColor(0x00, 0x00, 0xFF),
             "following text node should start after the wrapped title") &&
         ok;

    constexpr std::string_view browserBoxSizingHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 340px;
      height: 220px;
      background-color: #000000;
    }
    .content-box {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 260px;
      height: 20px;
      padding: 10px 18px;
      border: 1px solid #ff0000;
      background-color: #ff0000;
    }
    .measure-card {
      position: absolute;
      left: 5px;
      top: 60px;
      width: 260px;
      padding: 15px 18px 16px;
      border: 1px solid #224466;
      background-color: #224466;
    }
    .title {
      display: block;
      position: relative;
      margin-bottom: 5px;
      font-size: 16px;
      font-weight: bold;
    }
    .body {
      display: block;
      position: relative;
      font-size: 13px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="content-box"></div>
    <div class="measure-card">
      <selectable class="title">Animated card</selectable>
      <selectable class="body">Runtime style changes drive transform and opacity transitions.</selectable>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime browserBoxSizingRuntime(options);
    constexpr int browserBoxWidth = 340;
    constexpr int browserBoxHeight = 220;
    browserBoxSizingRuntime.resize(
        browserBoxWidth,
        browserBoxHeight,
        1.0f);
    if (!browserBoxSizingRuntime.loadDocumentFromString(
            browserBoxSizingHtml,
            "")) {
        std::cerr << "browser box sizing load failed: "
                  << browserBoxSizingRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t contentBoxRight = 0;
    uint32_t measuredCardInside = 0;
    uint32_t measuredCardOutside = 0;
    ok = renderPixelAt(
             browserBoxSizingRuntime,
             browserBoxWidth,
             browserBoxHeight,
             300,
             20,
             contentBoxRight) &&
         ok;
    ok = renderPixelAt(
             browserBoxSizingRuntime,
             browserBoxWidth,
             browserBoxHeight,
             20,
             145,
             measuredCardInside) &&
         ok;
    ok = renderPixelAt(
             browserBoxSizingRuntime,
             browserBoxWidth,
             browserBoxHeight,
             20,
             162,
             measuredCardOutside) &&
         ok;
    ok = expect(
             contentBoxRight == solidColor(0xFF, 0x00, 0x00),
             "default content-box width should exclude padding and border") &&
         ok;
    ok = expect(
             measuredCardInside == solidColor(0x22, 0x44, 0x66),
             "content-box text width should keep the card body visible") &&
         ok;
    ok = expect(
             measuredCardOutside == solidColor(0x00, 0x00, 0x00),
             "browser content-box sizing should avoid a spurious third line") &&
         ok;

    constexpr std::string_view balancedCardsHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 700px;
      height: 160px;
      background-color: #000000;
    }
    .row {
      position: absolute;
      left: 5px;
      top: 5px;
      width: 650px;
      display: flex;
      flex-direction: row;
      align-items: flex-start;
    }
    .notice-card {
      position: relative;
      flex-grow: 1;
      margin-right: 24px;
      padding: 15px 18px 16px;
      border: 1px solid #228844;
      background-color: #228844;
    }
    .motion-card {
      position: relative;
      width: 260px;
      flex-shrink: 0;
      padding: 15px 18px 16px;
      border: 1px solid #224488;
      background-color: #224488;
    }
    .title {
      display: block;
      position: relative;
      margin-bottom: 5px;
      font-size: 16px;
      font-weight: bold;
    }
    .notice-text {
      display: block;
      position: relative;
      font-size: 14px;
    }
    .motion-text {
      display: block;
      position: relative;
      font-size: 13px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="row">
      <div class="notice-card">
        <selectable class="title">Visible card</selectable>
        <selectable class="notice-text">This block uses display none, so hidden state removes it from layout and hit testing.</selectable>
      </div>
      <div class="motion-card">
        <selectable class="title">Animated card</selectable>
        <selectable class="motion-text">Runtime style changes drive transform and opacity transitions.</selectable>
      </div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime balancedCardsRuntime(options);
    constexpr int balancedCardsWidth = 700;
    constexpr int balancedCardsHeight = 160;
    balancedCardsRuntime.resize(
        balancedCardsWidth,
        balancedCardsHeight,
        1.0f);
    if (!balancedCardsRuntime.loadDocumentFromString(
            balancedCardsHtml,
            "")) {
        std::cerr << "balanced cards load failed: "
                  << balancedCardsRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t noticeCardInside = 0;
    uint32_t noticeCardOutside = 0;
    uint32_t motionCardInside = 0;
    uint32_t motionCardOutside = 0;
    ok = renderPixelAt(
             balancedCardsRuntime,
             balancedCardsWidth,
             balancedCardsHeight,
             20,
             90,
             noticeCardInside) &&
         ok;
    ok = renderPixelAt(
             balancedCardsRuntime,
             balancedCardsWidth,
             balancedCardsHeight,
             20,
             140,
             noticeCardOutside) &&
         ok;
    ok = renderPixelAt(
             balancedCardsRuntime,
             balancedCardsWidth,
             balancedCardsHeight,
             500,
             90,
             motionCardInside) &&
         ok;
    ok = renderPixelAt(
             balancedCardsRuntime,
             balancedCardsWidth,
             balancedCardsHeight,
             500,
             115,
             motionCardOutside) &&
         ok;
    ok = expect(
             noticeCardInside == solidColor(0x22, 0x88, 0x44),
             "flexible notice card should contain its wrapped text") &&
         ok;
    ok = expect(
             noticeCardOutside == solidColor(0x00, 0x00, 0x00),
             "flexible notice card should stop after its measured text lines") &&
         ok;
    ok = expect(
             motionCardInside == solidColor(0x22, 0x44, 0x88),
             "fixed motion card should contain its two-line text") &&
         ok;
    ok = expect(
             motionCardOutside == solidColor(0x00, 0x00, 0x00),
             "fixed motion card should keep browser-like auto height") &&
         ok;

    constexpr std::string_view inputHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .field {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 110px;
      height: 34px;
      background-color: #112233;
      color: #ffffff;
      font-size: 16px;
    }
    .field:focus {
      background-color: #334455;
    }
  </style>
</head>
<body>
  <div class="root">
    <input id="field" class="field" placeholder="search">
  </div>
</body>
</html>
)html";

    std::string clipboard;
    skui::RuntimeOptions inputOptions = options;
    inputOptions.readClipboardText = [&] { return clipboard; };
    inputOptions.writeClipboardText = [&](std::string_view text) { clipboard = std::string(text); };
    skui::Runtime inputRuntime(inputOptions);
    inputRuntime.resize(kWidth, kHeight, 1.0f);

    int inputEvents = 0;
    std::string inputValue;
    inputRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Input) {
            ++inputEvents;
            inputValue = event.value;
        }
    });

    if (!inputRuntime.loadDocumentFromString(inputHtml, "")) {
        std::cerr << "input load failed: " << inputRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t inputNormal = 0;
    uint32_t inputFocused = 0;
    ok = renderPixel(inputRuntime, 20, 20, inputNormal) && ok;
    sendMouse(inputRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
    ok = renderPixel(inputRuntime, 20, 20, inputFocused) && ok;
    sendText(inputRuntime, "a");
    sendText(inputRuntime, "b");
    sendMouse(inputRuntime, skui::EventType::MouseDown, 11.0f, 20.0f, true);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 11.0f, 20.0f, true);
    sendKey(inputRuntime, 'C', false, true);
    ok = expect(clipboard == "ab", "Shift+mouse should extend input selection from cursor to click position") && ok;
    sendMouse(inputRuntime, skui::EventType::MouseDown, 119.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 119.0f, 20.0f);
    sendKey(inputRuntime, 0x25);
    sendText(inputRuntime, "X");
    sendKey(inputRuntime, 0x08);
    sendKey(inputRuntime, 0x24);
    sendText(inputRuntime, ">");
    sendKey(inputRuntime, 0x23);
    sendText(inputRuntime, "<");
    sendMouse(inputRuntime, skui::EventType::MouseDown, 11.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 11.0f, 20.0f);
    sendText(inputRuntime, "^");
    sendMouse(inputRuntime, skui::EventType::MouseDown, 119.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 119.0f, 20.0f);
    sendText(inputRuntime, "$");
    sendMouse(inputRuntime, skui::EventType::MouseDown, 11.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseMove, 119.0f, 20.0f);
    sendMouse(inputRuntime, skui::EventType::MouseUp, 119.0f, 20.0f);
    sendText(inputRuntime, "all");
    sendKey(inputRuntime, 'A', false, true);
    sendKey(inputRuntime, 'C', false, true);
    ok = expect(clipboard == "all", "Ctrl+C should copy the selected input text") && ok;
    sendKey(inputRuntime, 'X', false, true);
    sendKey(inputRuntime, 'V', false, true);
    sendKey(inputRuntime, 0x25, true);
    sendKey(inputRuntime, 0x25, true);
    sendText(inputRuntime, "x");
    sendText(inputRuntime, " test");
    sendMouse(inputRuntime, skui::EventType::MouseDoubleClick, 50.0f, 20.0f);
    sendText(inputRuntime, "ok");
    sendIme(inputRuntime, skui::EventType::ImeComposition, "zhong");
    sendText(inputRuntime, "中");
    sendIme(inputRuntime, skui::EventType::ImeEnd);
    sendKey(inputRuntime, 'Z', false, true);
    ok = expect(inputValue == "ax ok", "Ctrl+Z should undo the previous single-line input edit") && ok;
    sendText(inputRuntime, "中");

    ok = expect(inputNormal != inputFocused, "input:focus should change rendered output") && ok;
    ok = expect(inputEvents == 17, "input text changes and undo should emit Input events") && ok;
    ok = expect(inputValue == "ax ok中", "single-line input should handle selection, clipboard, double-click, and IME commit") && ok;
    ok = testAlignedInput(options) && ok;

    constexpr std::string_view selectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .normal {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 90px;
      height: 24px;
      color: #ffffff;
      font-size: 16px;
    }
    selectable {
      position: absolute;
      left: 10px;
      top: 45px;
      width: 90px;
      height: 24px;
      color: #ffffff;
      font-size: 16px;
    }
    .padded {
      position: absolute;
      left: 10px;
      top: 68px;
      width: 120px;
      height: 20px;
      padding-left: 18px;
      color: #ffffff;
      font-size: 16px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="normal">plain copy</div>
    <selectable>hello copy</selectable>
    <selectable class="padded">能把最新的</selectable>
  </div>
</body>
</html>
)html";

    std::string selectableClipboard;
    skui::RuntimeOptions selectableOptions;
    selectableOptions.writeClipboardText = [&](std::string_view text) { selectableClipboard = std::string(text); };
    skui::Runtime selectableRuntime(selectableOptions);
    selectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!selectableRuntime.loadDocumentFromString(selectableHtml, "")) {
        std::cerr << "selectable load failed: " << selectableRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(selectableRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(selectableRuntime, skui::EventType::MouseMove, 100.0f, 20.0f);
    sendMouse(selectableRuntime, skui::EventType::MouseUp, 100.0f, 20.0f);
    sendKey(selectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard.empty(), "plain div text should not be selectable or copied") && ok;
    sendMouse(selectableRuntime, skui::EventType::MouseDown, 10.0f, 55.0f);
    sendMouse(selectableRuntime, skui::EventType::MouseMove, 100.0f, 55.0f);
    sendMouse(selectableRuntime, skui::EventType::MouseUp, 100.0f, 55.0f);
    sendKey(selectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "hello copy", "selectable tag should support drag selection and Ctrl+C") && ok;
    sendMouse(selectableRuntime, skui::EventType::MouseDoubleClick, 78.0f, 78.0f);
    sendKey(selectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "新", "selectable hit testing should account for text padding") && ok;
    sendMouse(selectableRuntime, skui::EventType::MouseDoubleClick, 126.0f, 78.0f);
    sendKey(selectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "能把最新的",
                "double-clicking selectable line-end whitespace should select all text") && ok;

    constexpr std::string_view selectableOverflowHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 80px;
      background-color: #000000;
    }
    selectable {
      position: absolute;
      top: 5px;
      width: 70px;
      height: 22px;
      color: #ffffff;
      font-size: 14px;
    }
    .visible {
      left: 10px;
    }
    .hidden {
      left: 100px;
      overflow: hidden;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable class="visible">alpha beta gamma</selectable>
    <selectable class="hidden">alpha beta gamma</selectable>
  </div>
</body>
</html>
)html";

    skui::Runtime selectableOverflowRuntime(options);
    selectableOverflowRuntime.resize(kWidth, kHeight, 1.0f);
    if (!selectableOverflowRuntime.loadDocumentFromString(
            selectableOverflowHtml,
            "")) {
        std::cerr << "selectable overflow load failed: "
                  << selectableOverflowRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> selectableOverflowPixels;
    ok = renderPixels(selectableOverflowRuntime, selectableOverflowPixels) && ok;
    const int visibleOverflowPixels =
        countBrightPixels(selectableOverflowPixels, 10, 32, 85, 55);
    const int hiddenOverflowPixels =
        countBrightPixels(selectableOverflowPixels, 100, 32, 175, 55);
    ok = expect(visibleOverflowPixels > 5,
                "selectable text should paint wrapped lines outside its box "
                "when overflow is visible") &&
         ok;
    ok = expect(hiddenOverflowPixels == 0,
                "selectable text should clip wrapped lines when overflow is hidden") &&
         ok;

    constexpr std::string_view dynamicSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .host {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 70px;
    }
    .dynamic-selectable {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 120px;
      height: 24px;
      color: #ffffff;
      font-size: 16px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="dynamic-host" class="host"></div>
  </div>
</body>
</html>
)html";

    selectableClipboard.clear();
    skui::Runtime dynamicSelectableRuntime(selectableOptions);
    dynamicSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!dynamicSelectableRuntime.loadDocumentFromString(dynamicSelectableHtml, "")) {
        std::cerr << "dynamic selectable load failed: "
                  << dynamicSelectableRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(dynamicSelectableRuntime.appendHtmlById(
                    "dynamic-host",
                    "<selectable id=\"dynamic-copy\" class=\"dynamic-selectable\">append ok</selectable>"),
                "dynamic DOM should append selectable text") && ok;
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseMove, 130.0f, 20.0f);
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseUp, 130.0f, 20.0f);
    sendKey(dynamicSelectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "append ok",
                "appended selectable text should support drag selection and Ctrl+C") && ok;
    selectableClipboard.clear();
    ok = expect(dynamicSelectableRuntime.replaceHtmlById(
                    "dynamic-copy",
                    "<selectable id=\"dynamic-copy\" class=\"dynamic-selectable\">replace ok</selectable>"),
                "dynamic DOM should replace selectable text") && ok;
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseMove, 130.0f, 20.0f);
    sendMouse(dynamicSelectableRuntime, skui::EventType::MouseUp, 130.0f, 20.0f);
    sendKey(dynamicSelectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "replace ok",
                "replaced selectable text should support drag selection and Ctrl+C") && ok;

    constexpr std::string_view multilineSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    selectable {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 70px;
      color: #ffffff;
      font-size: 16px;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable id="multi-copy"></selectable>
  </div>
</body>
</html>
)html";

    selectableClipboard.clear();
    skui::Runtime multilineSelectableRuntime(selectableOptions);
    multilineSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!multilineSelectableRuntime.loadDocumentFromString(multilineSelectableHtml, "")) {
        std::cerr << "multiline selectable load failed: "
                  << multilineSelectableRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(multilineSelectableRuntime.setValueById("multi-copy", "alpha\nbeta\ngamma"),
                "setValueById should update selectable multiline text") && ok;
    sendMouse(multilineSelectableRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(multilineSelectableRuntime, skui::EventType::MouseMove, 130.0f, 58.0f);
    sendMouse(multilineSelectableRuntime, skui::EventType::MouseUp, 130.0f, 58.0f);
    sendKey(multilineSelectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "alpha\nbeta\ngamma",
                "selectable should support drag selection across explicit text lines") && ok;

    constexpr std::string_view multilineSelectableValueHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    selectable {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 70px;
      color: #ffffff;
      font-size: 16px;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable value="one&#10;two&#10;three"></selectable>
  </div>
</body>
</html>
)html";

    selectableClipboard.clear();
    skui::Runtime multilineSelectableValueRuntime(selectableOptions);
    multilineSelectableValueRuntime.resize(kWidth, kHeight, 1.0f);
    if (!multilineSelectableValueRuntime.loadDocumentFromString(multilineSelectableValueHtml, "")) {
        std::cerr << "multiline selectable value load failed: "
                  << multilineSelectableValueRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(multilineSelectableValueRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(multilineSelectableValueRuntime, skui::EventType::MouseMove, 130.0f, 58.0f);
    sendMouse(multilineSelectableValueRuntime, skui::EventType::MouseUp, 130.0f, 58.0f);
    sendKey(multilineSelectableValueRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "one\ntwo\nthree",
                "selectable value attribute should preserve explicit text lines") && ok;

    constexpr std::string_view scrolledSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 120px;
      background-color: #000000;
    }
    .scroller {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 150px;
      height: 80px;
      overflow-y: auto;
      background-color: #111111;
    }
    selectable {
      position: absolute;
      left: 0px;
      top: 70px;
      width: 130px;
      height: 70px;
      color: #ffffff;
      font-size: 16px;
    }
    .bottom {
      position: absolute;
      left: 0px;
      top: 180px;
      width: 1px;
      height: 20px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="scroller">
      <selectable id="scrolled-copy"></selectable>
      <div class="bottom"></div>
    </div>
  </div>
</body>
</html>
)html";

    selectableClipboard.clear();
    skui::Runtime scrolledSelectableRuntime(selectableOptions);
    scrolledSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!scrolledSelectableRuntime.loadDocumentFromString(scrolledSelectableHtml, "")) {
        std::cerr << "scrolled selectable load failed: "
                  << scrolledSelectableRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(scrolledSelectableRuntime.setValueById("scrolled-copy", "red\ngreen\nblue"),
                "setValueById should update scrolled selectable multiline text") && ok;
    sendWheel(scrolledSelectableRuntime, 30.0f, 30.0f, -120.0f);
    ok = renderAfterScroll(scrolledSelectableRuntime) && ok;
    sendMouse(scrolledSelectableRuntime, skui::EventType::MouseDown, 10.0f, 40.0f);
    sendMouse(scrolledSelectableRuntime, skui::EventType::MouseMove, 130.0f, 78.0f);
    sendMouse(scrolledSelectableRuntime, skui::EventType::MouseUp, 130.0f, 78.0f);
    sendKey(scrolledSelectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "red\ngreen\nblue",
                "selectable should support multiline selection inside a scrolled container") && ok;

    constexpr std::string_view linkedSelectableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 120px;
      background-color: #000000;
    }
    selectable {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 150px;
      height: 70px;
      color: #ffffff;
      font-size: 16px;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable value="first&#10;open link&#10;last" data-links="6:15:open-url:https://example.com"></selectable>
  </div>
</body>
</html>
)html";

    selectableClipboard.clear();
    std::string linkedAction;
    skui::RuntimeOptions linkedOptions = selectableOptions;
    linkedOptions.onElementEvent = [&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Click) {
            linkedAction = event.action;
        }
    };
    skui::Runtime linkedSelectableRuntime(linkedOptions);
    linkedSelectableRuntime.resize(kWidth, kHeight, 1.0f);
    if (!linkedSelectableRuntime.loadDocumentFromString(linkedSelectableHtml, "")) {
        std::cerr << "linked selectable load failed: "
                  << linkedSelectableRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(linkedSelectableRuntime, skui::EventType::MouseDown, 10.0f, 20.0f);
    sendMouse(linkedSelectableRuntime, skui::EventType::MouseMove, 150.0f, 58.0f);
    sendMouse(linkedSelectableRuntime, skui::EventType::MouseUp, 150.0f, 58.0f);
    sendKey(linkedSelectableRuntime, 'C', false, true);
    ok = expect(selectableClipboard == "first\nopen link\nlast",
                "selectable links should not split multiline copy selection") && ok;
    linkedAction.clear();
    sendMouse(linkedSelectableRuntime, skui::EventType::MouseDown, 18.0f, 33.0f);
    sendMouse(linkedSelectableRuntime, skui::EventType::MouseUp, 18.0f, 33.0f);
    ok = expect(linkedAction == "open-url:https://example.com",
                "clicking a selectable link range should emit its action") && ok;

    constexpr std::string_view progressHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .bar {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 100px;
      height: 10px;
      background-color: #203040;
      color: #10c0b0;
    }
  </style>
</head>
<body>
  <div class="root">
    <progress id="bar" class="bar" value="40" max="100"></progress>
  </div>
</body>
</html>
)html";

    skui::Runtime progressRuntime(options);
    progressRuntime.resize(kWidth, kHeight, 1.0f);
    if (!progressRuntime.loadDocumentFromString(progressHtml, "")) {
        std::cerr << "progress load failed: " << progressRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t progressFill = 0;
    uint32_t progressTrack = 0;
    ok = renderPixel(progressRuntime, 20, 15, progressFill) && ok;
    ok = renderPixel(progressRuntime, 80, 15, progressTrack) && ok;
    ok = expect(progressFill == solidColor(0x10, 0xC0, 0xB0), "progress value should render filled track") && ok;
    ok = expect(progressTrack == solidColor(0x20, 0x30, 0x40), "progress max range should leave unfilled track") && ok;

    constexpr std::string_view borderRadiusHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .corner-box {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 40px;
      height: 40px;
      background-color: #ABCDEF;
      border-radius: 14px 0 0 0;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="corner-box"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime borderRadiusRuntime(options);
    borderRadiusRuntime.resize(kWidth, kHeight, 1.0f);
    if (!borderRadiusRuntime.loadDocumentFromString(borderRadiusHtml, "")) {
        std::cerr << "border radius load failed: " << borderRadiusRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t roundedTopLeft = 0;
    uint32_t squareTopRight = 0;
    uint32_t squareBottomLeft = 0;
    uint32_t squareBottomRight = 0;
    ok = renderPixel(borderRadiusRuntime, 12, 12, roundedTopLeft) && ok;
    ok = renderPixel(borderRadiusRuntime, 48, 12, squareTopRight) && ok;
    ok = renderPixel(borderRadiusRuntime, 12, 48, squareBottomLeft) && ok;
    ok = renderPixel(borderRadiusRuntime, 48, 48, squareBottomRight) && ok;
    ok = expect(roundedTopLeft == solidColor(0x00, 0x00, 0x00), "border-radius shorthand should round only the top-left corner") && ok;
    ok = expect(squareTopRight == solidColor(0xAB, 0xCD, 0xEF), "border-radius shorthand should keep the top-right corner square") && ok;
    ok = expect(squareBottomLeft == solidColor(0xAB, 0xCD, 0xEF), "border-radius shorthand should keep the bottom-left corner square") && ok;
    ok = expect(squareBottomRight == solidColor(0xAB, 0xCD, 0xEF), "border-radius shorthand should keep the bottom-right corner square") && ok;

    constexpr std::string_view mixedColorRoundedBorderHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .spinner {
      position: absolute;
      left: 10px;
      top: 10px;
      box-sizing: border-box;
      width: 30px;
      height: 30px;
      border: 4px solid #666666;
      border-top: 4px solid #ffffff;
      border-radius: 50%;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="spinner"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime mixedColorRoundedBorderRuntime(options);
    mixedColorRoundedBorderRuntime.resize(kWidth, kHeight, 1.0f);
    if (!mixedColorRoundedBorderRuntime.loadDocumentFromString(
            mixedColorRoundedBorderHtml,
            "")) {
        std::cerr << "mixed-color rounded border load failed: "
                  << mixedColorRoundedBorderRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> mixedColorRoundedBorderPixels;
    ok = renderPixels(mixedColorRoundedBorderRuntime,
                      mixedColorRoundedBorderPixels) && ok;
    ok = expect(pixelAt(mixedColorRoundedBorderPixels, 10, 10) ==
                    solidColor(0x00, 0x00, 0x00) &&
                    pixelAt(mixedColorRoundedBorderPixels, 25, 25) ==
                    solidColor(0x00, 0x00, 0x00),
                "rounded borders should preserve the outer corner and inner hole") &&
         ok;
    ok = expect(pixelAt(mixedColorRoundedBorderPixels, 25, 11) ==
                    solidColor(0xFF, 0xFF, 0xFF) &&
                    pixelAt(mixedColorRoundedBorderPixels, 11, 25) ==
                    solidColor(0x66, 0x66, 0x66),
                "rounded borders should preserve each side color") &&
         ok;
    ok = expect(pixelAt(mixedColorRoundedBorderPixels, 16, 17) !=
                    solidColor(0x00, 0x00, 0x00),
                "mixed-color rounded borders should keep a rounded inner edge") &&
         ok;

    constexpr std::string_view highDpiRoundedBoxHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 400px;
      height: 300px;
      background-color: #000000;
    }
    .large-rounded-box {
      position: absolute;
      left: 20px;
      top: 20px;
      width: 320px;
      height: 220px;
      background-color: #ffffff;
      border-radius: 40px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="large-rounded-box"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime highDpiRoundedBoxRuntime(options);
    if (!highDpiRoundedBoxRuntime.loadDocumentFromString(highDpiRoundedBoxHtml, "")) {
        std::cerr << "high DPI rounded box load failed: "
                  << highDpiRoundedBoxRuntime.lastError() << "\n";
        return 1;
    }

    constexpr int highDpiWidth = 800;
    constexpr int highDpiHeight = 600;
    std::vector<uint32_t> highDpiRoundedBoxPixels(
        static_cast<size_t>(highDpiWidth) * highDpiHeight,
        0);
    ok = expect(highDpiRoundedBoxRuntime.renderToBgraPixels(
                    highDpiRoundedBoxPixels.data(),
                    highDpiWidth,
                    highDpiHeight,
                    static_cast<size_t>(highDpiWidth) * sizeof(uint32_t),
                    2.0f),
                "large rounded box should render at high DPI") && ok;

    int smoothEdgeRows = 0;
    for (int y = 42; y < 119; ++y) {
        int firstEdgeX = -1;
        for (int x = 40; x < 120; ++x) {
            if (pixelAt(highDpiRoundedBoxPixels, highDpiWidth, x, y) !=
                solidColor(0x00, 0x00, 0x00)) {
                firstEdgeX = x;
                break;
            }
        }
        if (firstEdgeX >= 0 && firstEdgeX + 1 < 120 &&
            pixelAt(highDpiRoundedBoxPixels, highDpiWidth, firstEdgeX, y) !=
                pixelAt(highDpiRoundedBoxPixels, highDpiWidth, firstEdgeX + 1, y)) {
            ++smoothEdgeRows;
        }
    }
    ok = expect(smoothEdgeRows > 8,
                "large rounded boxes should retain device-resolution antialiasing at high DPI") && ok;

    constexpr std::string_view highDpiGradientHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 160px;
      height: 100px;
      background-color: #000000;
    }
    .gradient-box {
      position: absolute;
      left: 20px;
      top: 20px;
      width: 100px;
      height: 40px;
      background: linear-gradient(to right, #000000, #ffffff);
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="gradient-box"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime highDpiGradientRuntime(options);
    if (!highDpiGradientRuntime.loadDocumentFromString(highDpiGradientHtml, "")) {
        std::cerr << "high DPI gradient load failed: "
                  << highDpiGradientRuntime.lastError() << "\n";
        return 1;
    }

    constexpr int highDpiGradientWidth = 320;
    constexpr int highDpiGradientHeight = 200;
    std::vector<uint32_t> highDpiGradientPixels(
        static_cast<size_t>(highDpiGradientWidth) * highDpiGradientHeight,
        0);
    ok = expect(highDpiGradientRuntime.renderToBgraPixels(
                    highDpiGradientPixels.data(),
                    highDpiGradientWidth,
                    highDpiGradientHeight,
                    static_cast<size_t>(highDpiGradientWidth) * sizeof(uint32_t),
                    2.0f),
                "gradient box should render at high DPI") && ok;

    int repeatedDevicePixelPairs = 0;
    constexpr int gradientLeft = 40;
    constexpr int gradientTop = 40;
    constexpr int gradientLogicalWidth = 100;
    for (int logicalX = 4; logicalX < gradientLogicalWidth - 4; ++logicalX) {
        const int deviceX = gradientLeft + logicalX * 2;
        if (pixelAt(highDpiGradientPixels, highDpiGradientWidth, deviceX, gradientTop + 20) ==
            pixelAt(highDpiGradientPixels, highDpiGradientWidth, deviceX + 1, gradientTop + 20)) {
            ++repeatedDevicePixelPairs;
        }
    }
    ok = expect(repeatedDevicePixelPairs < 20,
                "gradients should be rasterized at device resolution instead of repeating cached pixels") && ok;

    constexpr std::string_view gradientOpacityHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: transparent;
    }
    .gradient-opacity {
      position: absolute;
      left: 20px;
      top: 20px;
      width: 100px;
      height: 40px;
      background: linear-gradient(to right, #ff0000, #0000ff);
      opacity: 0.5;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="gradient-opacity"></div>
  </div>
</body>
</html>
)html";
    skui::RuntimeOptions gradientOpacityOptions = options;
    gradientOpacityOptions.clearColor = SK_ColorTRANSPARENT;
    skui::Runtime gradientOpacityRuntime(gradientOpacityOptions);
    if (!gradientOpacityRuntime.loadDocumentFromString(gradientOpacityHtml, "")) {
        std::cerr << "gradient opacity load failed: "
                  << gradientOpacityRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t gradientOpacityStart = 0;
    uint32_t gradientOpacityEnd = 0;
    ok = renderPixel(gradientOpacityRuntime, 20, 40, gradientOpacityStart) && ok;
    ok = renderPixel(gradientOpacityRuntime, 119, 40, gradientOpacityEnd) && ok;
    const auto channelNear = [](unsigned actual, unsigned expected) {
        const unsigned difference = actual > expected ? actual - expected : expected - actual;
        return difference <= 3u;
    };
    ok = expect(channelNear((gradientOpacityStart >> 24u) & 0xFFu, 128u) &&
                    channelNear((gradientOpacityStart >> 16u) & 0xFFu, 128u) &&
                    channelNear((gradientOpacityStart >> 8u) & 0xFFu, 0u) &&
                    channelNear(gradientOpacityStart & 0xFFu, 0u),
                "gradient opacity should uniformly premultiply the first gradient color") && ok;
    ok = expect(channelNear((gradientOpacityEnd >> 24u) & 0xFFu, 128u) &&
                    channelNear((gradientOpacityEnd >> 16u) & 0xFFu, 0u) &&
                    channelNear((gradientOpacityEnd >> 8u) & 0xFFu, 0u) &&
                    channelNear(gradientOpacityEnd & 0xFFu, 128u),
                "gradient opacity should uniformly premultiply the last gradient color") && ok;

    constexpr std::string_view rgbaGradientHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: transparent;
    }
    .rgba-gradient {
      position: absolute;
      left: 20px;
      top: 10px;
      width: 100px;
      height: 60px;
      background: linear-gradient(
        to bottom,
        rgba(219, 255, 251, 0.78),
        rgba(186, 255, 253, 0.78),
        rgba(152, 255, 254, 0.78)
      );
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="rgba-gradient"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime rgbaGradientRuntime(gradientOpacityOptions);
    if (!rgbaGradientRuntime.loadDocumentFromString(rgbaGradientHtml, "")) {
        std::cerr << "rgba gradient load failed: " << rgbaGradientRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t rgbaGradientTop = 0;
    uint32_t rgbaGradientMiddle = 0;
    uint32_t rgbaGradientBottom = 0;
    ok = renderPixel(rgbaGradientRuntime, 40, 10, rgbaGradientTop) && ok;
    ok = renderPixel(rgbaGradientRuntime, 40, 40, rgbaGradientMiddle) && ok;
    ok = renderPixel(rgbaGradientRuntime, 40, 69, rgbaGradientBottom) && ok;
    ok = expect(channelNear((rgbaGradientTop >> 24u) & 0xFFu, 199u) &&
                    channelNear((rgbaGradientMiddle >> 24u) & 0xFFu, 199u) &&
                    channelNear((rgbaGradientBottom >> 24u) & 0xFFu, 199u),
                "rgba gradient stops should preserve uniform alpha across the gradient") && ok;

    constexpr std::string_view dynamicDomHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .dock {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 140px;
      height: 90px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="messages" class="dock"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime dynamicDomRuntime(options);
    dynamicDomRuntime.resize(kWidth, kHeight, 1.0f);
    if (!dynamicDomRuntime.loadDocumentFromString(dynamicDomHtml, "")) {
        std::cerr << "dynamic DOM load failed: " << dynamicDomRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t dynamicPixel = 0;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x00, 0x00, 0x00),
                "empty dynamic container should render background") && ok;
    ok = expect(dynamicDomRuntime.appendHtmlById(
                    "messages",
                    R"html(<div id="first" style="position: absolute; left: 0px; top: 0px; width: 20px; height: 20px; background-color: #112233"></div>)html"),
                "appendHtmlById should append a new element") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x11, 0x22, 0x33),
                "appended dynamic element should render") && ok;
    ok = expect(dynamicDomRuntime.appendHtmlById(
                    "messages",
                    R"html(<div id="last" style="position: absolute; left: 0px; top: 0px; width: 20px; height: 20px; background-color: #445566"></div>)html"),
                "appendHtmlById should draw appended siblings later") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x44, 0x55, 0x66),
                "appended sibling should paint above earlier sibling") && ok;
    ok = expect(dynamicDomRuntime.prependHtmlById(
                    "messages",
                    R"html(<div id="prepended" style="position: absolute; left: 0px; top: 0px; width: 20px; height: 20px; background-color: #778899"></div>)html"),
                "prependHtmlById should insert before existing children") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x44, 0x55, 0x66),
                "prepended sibling should stay behind later siblings") && ok;
    ok = expect(dynamicDomRuntime.replaceHtmlById(
                    "last",
                    R"html(<div id="replacement" style="position: absolute; left: 0px; top: 0px; width: 20px; height: 20px; background-color: #AABBCC"></div>)html"),
                "replaceHtmlById should replace an existing element") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0xAA, 0xBB, 0xCC),
                "replacement dynamic element should render") && ok;
    ok = expect(dynamicDomRuntime.setVisibleById("replacement", false),
                "setVisibleById should hide an element") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x11, 0x22, 0x33),
                "hidden dynamic element should not render") && ok;
    ok = expect(dynamicDomRuntime.setVisibleById("replacement", true),
                "setVisibleById should show an element again") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0xAA, 0xBB, 0xCC),
                "shown dynamic element should render again") && ok;
    ok = expect(dynamicDomRuntime.removeElementById("replacement"),
                "removeElementById should remove an element") && ok;
    ok = renderPixel(dynamicDomRuntime, 10, 10, dynamicPixel) && ok;
    ok = expect(dynamicPixel == solidColor(0x11, 0x22, 0x33),
                "removed dynamic element should no longer render") && ok;

    constexpr std::string_view mixedInlineHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root { position: relative; width: 140px; height: 90px; background: #000000; }
    .message {
      position: absolute;
      left: 0px;
      top: 20px;
      width: 140px;
      height: 28px;
      color: #ffffff;
      font-size: 18px;
      line-height: 1.2;
      text-align: center;
      white-space: nowrap;
    }
    #days { color: #ff0000; }
  </style>
</head>
<body>
  <div class="root">
    <div id="message" class="message">prefix <span id="days">3</span> suffix</div>
  </div>
</body>
</html>
)html";

    constexpr std::string_view explicitInlineHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root { position: relative; width: 140px; height: 90px; background: #000000; }
    .message {
      position: absolute;
      left: 0px;
      top: 20px;
      width: 140px;
      height: 28px;
      display: flex;
      flex-direction: row;
      align-items: baseline;
      justify-content: center;
      color: #ffffff;
      font-size: 18px;
      line-height: 1.2;
      white-space: nowrap;
    }
    .part { flex-shrink: 0; }
    #days { flex-shrink: 0; color: #ff0000; }
  </style>
</head>
<body>
  <div class="root">
    <div class="message">
      <span class="part">prefix&nbsp;</span><span id="days">3</span><span class="part">&nbsp;suffix</span>
    </div>
  </div>
</body>
</html>
)html";

    const auto redBounds = [](const std::vector<uint32_t>& pixels) {
        std::array<int, 3> bounds = {kWidth, -1, 0};
        for (int y = 20; y < 48; ++y) {
            for (int x = 0; x < kWidth; ++x) {
                if (!isMostlyRed(pixelAt(pixels, x, y))) {
                    continue;
                }
                bounds[0] = std::min(bounds[0], x);
                bounds[1] = std::max(bounds[1], x);
                ++bounds[2];
            }
        }
        return bounds;
    };

    skui::Runtime mixedInlineRuntime(options);
    skui::Runtime explicitInlineRuntime(options);
    mixedInlineRuntime.resize(kWidth, kHeight, 1.0f);
    explicitInlineRuntime.resize(kWidth, kHeight, 1.0f);
    if (!mixedInlineRuntime.loadDocumentFromString(mixedInlineHtml, "") ||
        !explicitInlineRuntime.loadDocumentFromString(explicitInlineHtml, "")) {
        std::cerr << "mixed inline load failed: "
                  << mixedInlineRuntime.lastError() << " / "
                  << explicitInlineRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(mixedInlineRuntime.setTextById("days", "30"),
                "mixed inline text update should succeed") && ok;
    ok = expect(explicitInlineRuntime.setTextById("days", "30"),
                "reference inline text update should succeed") && ok;
    ok = expect(mixedInlineRuntime.textContentById("message") ==
                    std::optional<std::string>{"prefix 30 suffix"},
                "mixed inline text should preserve DOM text order after an update") && ok;
    std::vector<uint32_t> mixedInlinePixels;
    std::vector<uint32_t> explicitInlinePixels;
    ok = renderPixels(mixedInlineRuntime, mixedInlinePixels) && ok;
    ok = renderPixels(explicitInlineRuntime, explicitInlinePixels) && ok;
    const std::array<int, 3> mixedInlineRedBounds = redBounds(mixedInlinePixels);
    const std::array<int, 3> explicitInlineRedBounds = redBounds(explicitInlinePixels);
    ok = expect(std::abs(mixedInlineRedBounds[0] - explicitInlineRedBounds[0]) <= 1 &&
                    std::abs(mixedInlineRedBounds[1] - explicitInlineRedBounds[1]) <= 1 &&
                    mixedInlineRedBounds[2] == explicitInlineRedBounds[2],
                "mixed inline text should keep the dynamic span in document order") && ok;

    constexpr std::string_view visibilityHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .stack {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 140px;
      flex-direction: column;
    }
    .slot {
      width: 40px;
      height: 20px;
      flex-shrink: 0;
    }
    .hidden-slot {
      visibility: hidden;
      background-color: #112233;
    }
    .child-fill {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 40px;
      height: 20px;
      background-color: #445566;
    }
    .after-slot {
      background-color: #778899;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="stack">
      <div id="hidden-slot" class="slot hidden-slot">
        <div class="child-fill"></div>
      </div>
      <div id="after-slot" class="slot after-slot"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime visibilityRuntime(options);
    visibilityRuntime.resize(kWidth, kHeight, 1.0f);
    if (!visibilityRuntime.loadDocumentFromString(visibilityHtml, "")) {
        std::cerr << "visibility load failed: " << visibilityRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t hiddenSlotPixel = 0;
    uint32_t preservedLayoutPixel = 0;
    ok = renderPixel(visibilityRuntime, 10, 10, hiddenSlotPixel) && ok;
    ok = renderPixel(visibilityRuntime, 10, 30, preservedLayoutPixel) && ok;
    ok = expect(hiddenSlotPixel == solidColor(0x00, 0x00, 0x00),
                "visibility:hidden should hide descendants") && ok;
    ok = expect(preservedLayoutPixel == solidColor(0x77, 0x88, 0x99),
                "visibility:hidden should preserve layout space") && ok;

    constexpr std::string_view transitionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
      background-color: #0044ff;
      transition: transform 80ms linear, opacity 80ms linear;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="card" class="card"></div>
  </div>
</body>
</html>
)html";

    std::atomic_int animationRedraws{0};
    skui::RuntimeOptions transitionOptions = options;
    transitionOptions.requestRedraw = [&] {
        animationRedraws.fetch_add(1);
    };
    skui::Runtime transitionRuntime(transitionOptions);
    transitionRuntime.resize(kWidth, kHeight, 1.0f);
    if (!transitionRuntime.loadDocumentFromString(transitionHtml, "")) {
        std::cerr << "transition load failed: " << transitionRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t originPixel = 0;
    uint32_t translatedPixel = 0;
    ok = renderPixel(transitionRuntime, 15, 15, originPixel) && ok;
    ok = renderPixel(transitionRuntime, 55, 15, translatedPixel) && ok;
    ok = expect(isMostlyBlue(originPixel), "transition test card should initially render at origin") && ok;
    ok = expect(translatedPixel == solidColor(0x00, 0x00, 0x00),
                "transition test translated slot should initially be empty") && ok;
    ok = expect(transitionRuntime.setStyleById("card", "transform: translateX(40px);"),
                "transform transition style update should apply") && ok;
    ok = expect(animationRedraws.load() > 0,
                "transition should request redraw frames after style update") && ok;
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    ok = renderPixel(transitionRuntime, 15, 15, originPixel) && ok;
    ok = renderPixel(transitionRuntime, 55, 15, translatedPixel) && ok;
    ok = expect(isMostlyBlue(originPixel),
                "render should not advance a transition without tick") && ok;
    ok = expect(translatedPixel == solidColor(0x00, 0x00, 0x00),
                "render should preserve the current transition frame") && ok;
    (void)transitionRuntime.tick(0.12f);
    ok = renderPixel(transitionRuntime, 15, 15, originPixel) && ok;
    ok = renderPixel(transitionRuntime, 55, 15, translatedPixel) && ok;
    ok = expect(originPixel == solidColor(0x00, 0x00, 0x00),
                "transform transition should move the card away from origin") && ok;
    ok = expect(isMostlyBlue(translatedPixel),
                "transform transition should render at translated position") && ok;
    ok = expect(transitionRuntime.setStyleById("card",
                                               "transform: translateX(40px); opacity:0.2;"),
                "opacity transition style update should apply") && ok;
    (void)transitionRuntime.tick(0.12f);
    ok = renderPixel(transitionRuntime, 55, 15, translatedPixel) && ok;
    ok = expect(isDimBlue(translatedPixel),
                "opacity transition should blend the card toward transparency") && ok;
    ok = expect(transitionRuntime.setStyleById("card",
                                               "transform: translateX(40px); opacity:1;"),
                "opacity transition should support fading back in") && ok;
    (void)transitionRuntime.tick(0.12f);
    ok = renderPixel(transitionRuntime, 55, 15, translatedPixel) && ok;
    ok = expect(isMostlyBlue(translatedPixel),
                "opacity transition should restore the fully visible card") && ok;

    constexpr std::string_view heightTransitionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 100px;
      height: 100px;
      background-color: #000000;
    }
    .stack {
      width: 20px;
      height: 100px;
      display: flex;
      flex-direction: column;
      align-items: flex-start;
    }
    .expander {
      width: 20px;
      height: 20px;
      flex-shrink: 0;
      background-color: #ff0000;
      transition: height 100ms linear;
    }
    .follower {
      width: 20px;
      height: 20px;
      flex-shrink: 0;
      background-color: #00ff00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="stack">
      <div id="expander" class="expander"></div>
      <div class="follower"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime heightTransitionRuntime(options);
    heightTransitionRuntime.resize(kWidth, kHeight, 1.0f);
    if (!heightTransitionRuntime.loadDocumentFromString(heightTransitionHtml, "")) {
        std::cerr << "height transition load failed: "
                  << heightTransitionRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t initialFollowerPixel = 0;
    uint32_t halfHeightPixel = 0;
    uint32_t halfFollowerPixel = 0;
    uint32_t finalHeightPixel = 0;
    uint32_t finalFollowerPixel = 0;
    ok = renderPixel(heightTransitionRuntime, 10, 25, initialFollowerPixel) && ok;
    ok = expect(initialFollowerPixel == solidColor(0x00, 0xFF, 0x00),
                "height transition follower should start below initial height") && ok;
    ok = expect(heightTransitionRuntime.setStyleById("expander", "height:60px;"),
                "height transition style update should apply") && ok;
    ok = renderPixel(heightTransitionRuntime, 10, 25, initialFollowerPixel) && ok;
    ok = expect(initialFollowerPixel == solidColor(0x00, 0xFF, 0x00),
                "height transition should not advance without tick") && ok;
    ok = expect(heightTransitionRuntime.tick(0.05f),
                "height transition should request an intermediate frame") && ok;
    ok = renderPixel(heightTransitionRuntime, 10, 25, halfHeightPixel) && ok;
    ok = renderPixel(heightTransitionRuntime, 10, 45, halfFollowerPixel) && ok;
    ok = expect(halfHeightPixel == solidColor(0xFF, 0x00, 0x00),
                "height transition should interpolate the animated element height") && ok;
    ok = expect(halfFollowerPixel == solidColor(0x00, 0xFF, 0x00),
                "height transition should relayout following siblings each frame") && ok;
    (void)heightTransitionRuntime.tick(0.06f);
    ok = renderPixel(heightTransitionRuntime, 10, 45, finalHeightPixel) && ok;
    ok = renderPixel(heightTransitionRuntime, 10, 65, finalFollowerPixel) && ok;
    ok = expect(finalHeightPixel == solidColor(0xFF, 0x00, 0x00),
                "height transition should reach the target height") && ok;
    ok = expect(finalFollowerPixel == solidColor(0x00, 0xFF, 0x00),
                "height transition should leave siblings at their final layout") && ok;

    constexpr std::string_view cssTransformHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .box {
      position: absolute;
      left: 10px;
      width: 10px;
      height: 10px;
      transform-origin: left top;
    }
    .first {
      top: 10px;
      background-color: #ff0000;
      transform: translateX(20px) scale(2);
    }
    .second {
      top: 40px;
      background-color: #00ff00;
      transform: scale(2) translateX(20px);
    }
    .origin {
      top: 65px;
      background-color: #0044ff;
      transform: scale(2);
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="box first"></div>
    <div class="box second"></div>
    <div class="box origin"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime cssTransformRuntime(options);
    cssTransformRuntime.resize(kWidth, kHeight, 1.0f);
    if (!cssTransformRuntime.loadDocumentFromString(cssTransformHtml, "")) {
        std::cerr << "css transform load failed: "
                  << cssTransformRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t orderedTranslateThenScale = 0;
    uint32_t orderedScaleThenTranslate = 0;
    uint32_t originScaledEdge = 0;
    ok = renderPixel(cssTransformRuntime, 35, 15, orderedTranslateThenScale) && ok;
    ok = renderPixel(cssTransformRuntime, 55, 45, orderedScaleThenTranslate) && ok;
    ok = renderPixel(cssTransformRuntime, 28, 70, originScaledEdge) && ok;
    ok = expect(isMostlyRed(orderedTranslateThenScale),
                "CSS transform should preserve translate-before-scale order") && ok;
    ok = expect(isMostlyGreen(orderedScaleThenTranslate),
                "CSS transform should preserve scale-before-translate order") && ok;
    ok = expect(isMostlyBlue(originScaledEdge),
                "transform-origin:left top should scale from the top-left corner") && ok;

    constexpr std::string_view easeTransitionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    #ease-card {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 10px;
      height: 10px;
      background-color: #ff0000;
      transition: transform 100ms ease;
    }
  </style>
</head>
<body>
  <div class="root"><div id="ease-card"></div></div>
</body>
</html>
)html";

    skui::Runtime easeRuntime(options);
    easeRuntime.resize(kWidth, kHeight, 1.0f);
    if (!easeRuntime.loadDocumentFromString(easeTransitionHtml, "")) {
        std::cerr << "ease transition load failed: "
                  << easeRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(easeRuntime.setStyleById("ease-card",
                                         "transform: translateX(80px);"),
                "ease transition style update should apply") && ok;
    (void)easeRuntime.tick(0.05f);
    uint32_t easedPixel = 0;
    ok = renderPixel(easeRuntime, 75, 15, easedPixel) && ok;
    ok = expect(isMostlyRed(easedPixel),
                "CSS ease should use the standard cubic-bezier curve") && ok;

    constexpr std::string_view keyframeTransformHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    @keyframes moveFade {
      from {
        transform: translateX(0px);
        opacity: 1;
      }
      to {
        transform: translateX(40px);
        opacity: 0.2;
      }
    }
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
      background-color: #0044ff;
      animation: moveFade 100ms linear forwards;
    }
  </style>
</head>
<body>
  <div class="root"><div class="card"></div></div>
</body>
</html>
)html";

    skui::Runtime keyframeTransformRuntime(options);
    keyframeTransformRuntime.resize(kWidth, kHeight, 1.0f);
    if (!keyframeTransformRuntime.loadDocumentFromString(keyframeTransformHtml, "")) {
        std::cerr << "keyframe transform load failed: "
                  << keyframeTransformRuntime.lastError() << "\n";
        return 1;
    }
    (void)keyframeTransformRuntime.tick(0.12f);
    uint32_t keyframeOriginPixel = 0;
    uint32_t keyframeTargetPixel = 0;
    ok = renderPixel(keyframeTransformRuntime, 15, 15, keyframeOriginPixel) && ok;
    ok = renderPixel(keyframeTransformRuntime, 55, 15, keyframeTargetPixel) && ok;
    ok = expect(keyframeOriginPixel == solidColor(0x00, 0x00, 0x00),
                "transform keyframe should move the card away from origin") && ok;
    ok = expect(isDimBlue(keyframeTargetPixel),
                "opacity keyframe should fade the transformed card") && ok;

    const auto runSpriteAnimationTest = [&] {
        const std::filesystem::path spriteFixtureDir =
            std::filesystem::temp_directory_path() /
            "skui-sprite-animation-test";
        std::error_code spriteError;
        std::filesystem::create_directories(spriteFixtureDir,
                                            spriteError);
        ok = expect(writeSpritePngFixture(spriteFixtureDir /
                                          "sprite.png"),
                    "sprite bitmap fixture should be written") && ok;

        constexpr std::string_view spriteHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    @keyframes spriteFrames {
      0% { background-position: 0% 0%; }
      25% { background-position: 100% 0%; }
      50% { background-position: 0% 100%; }
      75%, 100% { background-position: 100% 100%; }
    }
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .sprite {
      position: absolute;
      top: 10px;
      width: 20px;
      height: 20px;
      background-image: url("sprite.png");
      background-size: 200% 200%;
      background-repeat: no-repeat;
    }
    .static-frame {
      left: 10px;
      background-position: 100% 0%;
    }
    .paused-frame {
      left: 40px;
      animation: spriteFrames 400ms step-end -100ms infinite paused;
    }
    .running-frame {
      left: 70px;
      animation: spriteFrames 400ms step-end infinite;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="sprite static-frame"></div>
    <div class="sprite paused-frame"></div>
    <div class="sprite running-frame"></div>
  </div>
</body>
</html>
)html";

        {
            std::atomic_int spriteRedraws{0};
            skui::RuntimeOptions spriteOptions = options;
            spriteOptions.requestRedraw = [&] {
                spriteRedraws.fetch_add(1);
            };
            skui::Runtime spriteRuntime(spriteOptions);
            spriteRuntime.resize(kWidth, kHeight, 1.0f);
            if (!spriteRuntime.loadDocumentFromString(
                    spriteHtml,
                    utf8PathText(spriteFixtureDir))) {
                std::cerr << "sprite load failed: "
                          << spriteRuntime.lastError() << "\n";
                ok = false;
                return;
            }

            uint32_t staticSpritePixel = 0;
            uint32_t pausedSpritePixel = 0;
            uint32_t runningSpritePixel = 0;
            bool spriteReady = false;
            for (int retry = 0; retry < 100 && !spriteReady; ++retry) {
                ok = renderPixel(spriteRuntime,
                                 20,
                                 20,
                                 staticSpritePixel) && ok;
                ok = renderPixel(spriteRuntime,
                                 50,
                                 20,
                                 pausedSpritePixel) && ok;
                ok = renderPixel(spriteRuntime,
                                 80,
                                 20,
                                 runningSpritePixel) && ok;
                spriteReady = isMostlyGreen(staticSpritePixel) &&
                              isMostlyGreen(pausedSpritePixel) &&
                              isMostlyRed(runningSpritePixel);
                if (!spriteReady) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(10));
                }
            }
            ok = expect(
                     isMostlyGreen(staticSpritePixel),
                     "background-position should select the right-top sprite frame") &&
                 ok;
            ok = expect(
                     isMostlyGreen(pausedSpritePixel),
                     "paused keyframe animation should hold the delayed sprite frame") &&
                 ok;
            ok = expect(
                     spriteRedraws.load() > 0,
                     "running sprite animation should request redraw frames") &&
                 ok;
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
            ok = renderPixel(spriteRuntime,
                             80,
                             20,
                             runningSpritePixel) && ok;
            ok = expect(
                     isMostlyRed(runningSpritePixel),
                     "render should not advance a running sprite without tick") &&
                 ok;
            ok = expect(
                     spriteRuntime.tick(0.1f),
                     "infinite sprite animation should keep requesting ticks") &&
                 ok;
            ok = renderPixel(spriteRuntime,
                             80,
                             20,
                             runningSpritePixel) && ok;
            ok = renderPixel(spriteRuntime,
                             50,
                             20,
                             pausedSpritePixel) && ok;
            ok = expect(
                     isMostlyGreen(runningSpritePixel),
                     "tick should advance the running sprite to the next frame") &&
                 ok;
            ok = expect(
                     isMostlyGreen(pausedSpritePixel),
                     "tick should not advance a paused sprite animation") &&
                 ok;
        }
        std::filesystem::remove_all(spriteFixtureDir);
    };

    const std::filesystem::path imageFixtureDir = std::filesystem::temp_directory_path() / "skui-image-test";
    std::error_code ec;
    std::filesystem::create_directories(imageFixtureDir, ec);

    const auto imageHtmlForSource = [](std::string_view source) {
        std::string html = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .photo {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
    }
  </style>
</head>
<body>
  <div class="root">
    <img class="photo" src=")html";
        html += source;
        html += R"html(">
  </div>
</body>
</html>
)html";
        return html;
    };

    struct ImageFixture {
        const char* fileName = nullptr;
        bool (*write)(const std::filesystem::path&) = nullptr;
    };
    const ImageFixture imageFixtures[] = {
        {"red.bmp", writeRedBmpFixture},
        {"red.png", writeRedPngFixture},
        {"red.jpg", writeRedJpegFixture},
        {"red.webp", writeRedWebpFixture},
    };

    for (const ImageFixture& fixture : imageFixtures) {
        const std::filesystem::path imageFixturePath = imageFixtureDir / fixture.fileName;
        ok = expect(fixture.write(imageFixturePath),
                    std::string("bitmap test fixture should be written: ") + fixture.fileName) && ok;

        std::atomic_int imageRedraws{0};
        skui::RuntimeOptions imageOptions = options;
        imageOptions.requestRedraw = [&] {
            imageRedraws.fetch_add(1);
        };
        skui::Runtime imageRuntime(imageOptions);
        imageRuntime.resize(kWidth, kHeight, 1.0f);
        const std::string imageHtml = imageHtmlForSource(fixture.fileName);
        if (!imageRuntime.loadDocumentFromString(imageHtml, imageFixtureDir.string())) {
            std::cerr << "image load failed: " << imageRuntime.lastError() << "\n";
            return 1;
        }
        uint32_t imageBefore = 0;
        uint32_t imageAfter = 0;
        ok = renderPixel(imageRuntime, 20, 20, imageBefore) && ok;
        waitForDirty(imageRuntime);
        ok = renderPixel(imageRuntime, 20, 20, imageAfter) && ok;
        ok = expect(
                 imageBefore == solidColor(0x00, 0x00, 0x00) ||
                     isMostlyRed(imageBefore),
                 std::string("async bitmap first render should be pending or ready: ") +
                     fixture.fileName) &&
             ok;
        ok = expect(imageRedraws.load() > 0,
                    std::string("async bitmap image load should request redraw: ") + fixture.fileName) && ok;
        ok = expect(isMostlyRed(imageAfter),
                    std::string("async bitmap image should render after loading: ") + fixture.fileName) && ok;
    }

    {
        const std::string dataUrl = redPngDataUrl();
        ok = expect(!dataUrl.empty(),
                    "inline PNG data URL fixture should be encoded") && ok;

        std::atomic_int dataUrlRedraws{0};
        skui::RuntimeOptions dataUrlOptions = options;
        dataUrlOptions.requestRedraw = [&] {
            dataUrlRedraws.fetch_add(1);
        };
        skui::Runtime dataUrlRuntime(dataUrlOptions);
        dataUrlRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(dataUrlRuntime.loadDocumentFromString(
                        imageHtmlForSource(dataUrl),
                        imageFixtureDir.string()),
                    "inline PNG data URL document should load") && ok;
        uint32_t dataUrlPixel = 0;
        ok = renderPixel(dataUrlRuntime, 20, 20, dataUrlPixel) && ok;
        waitForDirty(dataUrlRuntime);
        ok = renderPixel(dataUrlRuntime, 20, 20, dataUrlPixel) && ok;
        ok = expect(dataUrlRedraws.load() > 0,
                    "inline PNG data URL should request redraw after decoding") && ok;
        ok = expect(isMostlyRed(dataUrlPixel),
                    "inline PNG data URL should render decoded pixels") && ok;
    }

    {
        skui::Runtime invalidDataUrlRuntime(options);
        invalidDataUrlRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(invalidDataUrlRuntime.loadDocumentFromString(
                        imageHtmlForSource("data:image/png;base64,not-base64"),
                        imageFixtureDir.string()),
                    "invalid inline PNG document should still load") && ok;
        uint32_t invalidDataUrlPixel = 0;
        ok = renderPixel(invalidDataUrlRuntime,
                         20,
                         20,
                         invalidDataUrlPixel) && ok;
        waitForDirty(invalidDataUrlRuntime);
        ok = renderPixel(invalidDataUrlRuntime,
                         20,
                         20,
                         invalidDataUrlPixel) && ok;
        const skui::MemoryStats invalidDataUrlStats =
            invalidDataUrlRuntime.memoryStats();
        ok = expect(invalidDataUrlStats.bitmapImages.failedImageCount == 1,
                    "invalid inline PNG data URL should fail without crashing") && ok;
        ok = expect(invalidDataUrlPixel == solidColor(0x00, 0x00, 0x00),
                    "invalid inline PNG data URL should leave the background visible") && ok;
    }

    {
        constexpr std::string_view intrinsicImageHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body {
      margin: 0;
      align-items: flex-start;
    }
    body, #content, #intrinsic-image {
      flex-shrink: 0;
    }
    #content {
      position: relative;
      align-self: flex-start;
      align-items: flex-start;
    }
  </style>
</head>
<body><div id="content"><img id="intrinsic-image" src="red.jpg"></div></body>
</html>
)html";

        skui::Runtime intrinsicImageRuntime(options);
        intrinsicImageRuntime.resize(100, 100, 1.0f);
        ok = expect(intrinsicImageRuntime.loadDocumentFromString(
                        intrinsicImageHtml, imageFixtureDir.string()),
                    "intrinsic bitmap document should load") && ok;
        intrinsicImageRuntime.clearDirty();
        waitForDirty(intrinsicImageRuntime);
        const bool intrinsicImagePending = intrinsicImageRuntime.tick(0.0f);
        (void)intrinsicImagePending;
        const std::optional<skui::LayoutSize> contentSize =
            intrinsicImageRuntime.contentSize();
        ok = expect(contentSize.has_value() &&
                        contentSize->width == 2.0f &&
                        contentSize->height == 2.0f,
                    "auto-sized bitmap should contribute decoded dimensions to content size") && ok;

        constexpr std::string_view scaledIntrinsicImageHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { margin: 0; align-items: flex-start; }
    body, #scaled-image { flex-shrink: 0; }
    #scaled-image { width: 1px; }
  </style>
</head>
<body><img id="scaled-image" src="red.png"></body>
</html>
)html";
        skui::Runtime scaledIntrinsicImageRuntime(options);
        scaledIntrinsicImageRuntime.resize(100, 100, 1.0f);
        ok = expect(scaledIntrinsicImageRuntime.loadDocumentFromString(
                        scaledIntrinsicImageHtml, imageFixtureDir.string()),
                    "scaled intrinsic bitmap document should load") && ok;
        scaledIntrinsicImageRuntime.clearDirty();
        waitForDirty(scaledIntrinsicImageRuntime);
        const bool scaledIntrinsicImagePending =
            scaledIntrinsicImageRuntime.tick(0.0f);
        (void)scaledIntrinsicImagePending;
        const std::optional<skui::LayoutSize> scaledContentSize =
            scaledIntrinsicImageRuntime.contentSize();
        ok = expect(scaledContentSize.has_value() &&
                        scaledContentSize->width == 1.0f &&
                        scaledContentSize->height == 1.0f,
                    "one explicit bitmap dimension should scale the auto dimension") && ok;
    }

    {
        constexpr std::string_view parentOpacityImageHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: transparent;
    }
    .opacity-group {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 40px;
      height: 20px;
      background-color: #0000ff;
      opacity: 0.5;
    }
    .opacity-image {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 20px;
      height: 20px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="opacity-group">
      <img class="opacity-image" src="red.png">
    </div>
  </div>
</body>
</html>
)html";
        skui::RuntimeOptions parentOpacityOptions = options;
        parentOpacityOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime parentOpacityRuntime(parentOpacityOptions);
        parentOpacityRuntime.resize(kWidth, kHeight, 1.0f);
        if (!parentOpacityRuntime.loadDocumentFromString(
                parentOpacityImageHtml,
                imageFixtureDir.string())) {
            std::cerr << "parent opacity image load failed: "
                      << parentOpacityRuntime.lastError() << "\n";
            return 1;
        }

        uint32_t imagePixel = 0;
        uint32_t backgroundPixel = 0;
        ok = renderPixel(parentOpacityRuntime, 15, 15, imagePixel) && ok;
        waitForDirty(parentOpacityRuntime);
        ok = renderPixel(parentOpacityRuntime, 15, 15, imagePixel) && ok;
        ok = renderPixel(parentOpacityRuntime, 45, 15, backgroundPixel) && ok;
        ok = expect(channelNear(colorChannel(imagePixel, 24u), 128u) &&
                        channelNear(colorChannel(imagePixel, 16u), 128u) &&
                        channelNear(colorChannel(imagePixel, 8u), 0u) &&
                        channelNear(colorChannel(imagePixel, 0u), 0u),
                    "parent opacity should composite bitmap children as one group") && ok;
        ok = expect(channelNear(colorChannel(backgroundPixel, 24u), 128u) &&
                        channelNear(colorChannel(backgroundPixel, 16u), 0u) &&
                        channelNear(colorChannel(backgroundPixel, 8u), 0u) &&
                        channelNear(colorChannel(backgroundPixel, 0u), 128u),
                    "parent opacity should apply uniformly to its own background") && ok;
    }

    {
        constexpr std::string_view imageOpacityTransitionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: transparent;
    }
    .photo {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
      opacity: 1;
      visibility: visible;
      transition: opacity 100ms linear;
    }
    .photo.hidden {
      opacity: 0;
      visibility: hidden;
    }
  </style>
</head>
<body>
  <div class="root">
    <img id="transition-photo" class="photo hidden" src="red.png">
  </div>
</body>
</html>
)html";
        skui::RuntimeOptions imageTransitionOptions = options;
        imageTransitionOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime imageTransitionRuntime(imageTransitionOptions);
        imageTransitionRuntime.resize(kWidth, kHeight, 1.0f);
        if (!imageTransitionRuntime.loadDocumentFromString(
                imageOpacityTransitionHtml,
                imageFixtureDir.string())) {
            std::cerr << "image opacity transition load failed: "
                      << imageTransitionRuntime.lastError() << "\n";
            return 1;
        }

        uint32_t transitionPixel = 0;
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        waitForDirty(imageTransitionRuntime);
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        ok = expect(colorChannel(transitionPixel, 24u) == 0u,
                    "hidden transition image should remain transparent after decoding") && ok;
        ok = expect(imageTransitionRuntime.removeClassById(
                        "transition-photo",
                        "hidden"),
                    "image fade hidden class should be removed") && ok;
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        ok = expect(colorChannel(transitionPixel, 24u) == 0u,
                    "image opacity transition should render its old value before the first tick") && ok;
        (void)imageTransitionRuntime.tick(0.05f);
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        ok = expect(channelNear(colorChannel(transitionPixel, 24u), 128u) &&
                        channelNear(colorChannel(transitionPixel, 16u), 128u),
                    "image opacity transition should render half opacity at its midpoint") && ok;
        imageTransitionRuntime.beginUpdate();
        ok = expect(imageTransitionRuntime.addClassById(
                        "transition-photo",
                        "hidden"),
                    "batched refresh should apply its intermediate hidden class") && ok;
        ok = expect(imageTransitionRuntime.removeClassById(
                        "transition-photo",
                        "hidden"),
                    "batched refresh should restore its final visible class") && ok;
        imageTransitionRuntime.endUpdate();
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        ok = expect(channelNear(colorChannel(transitionPixel, 24u), 128u) &&
                        channelNear(colorChannel(transitionPixel, 16u), 128u),
                    "batched no-op refresh should preserve transition progress") && ok;
        (void)imageTransitionRuntime.tick(0.05f);
        ok = renderPixel(imageTransitionRuntime, 15, 15, transitionPixel) && ok;
        ok = expect(colorChannel(transitionPixel, 24u) == 255u &&
                        colorChannel(transitionPixel, 16u) == 255u,
                    "image opacity transition should finish fully visible") && ok;
    }

    {
        const std::filesystem::path fixturePath =
            imageFixtureDir / "semi-transparent-srgb.png";
        ok = expect(writeSemiTransparentSrgbPngFixture(fixturePath),
                    "semi-transparent sRGB fixture should be written") && ok;

        skui::RuntimeOptions linearImageOptions = options;
        linearImageOptions.clearColor = SK_ColorTRANSPARENT;
        skui::Runtime linearImageRuntime(linearImageOptions);
        linearImageRuntime.resize(kWidth, kHeight, 1.0f);
        const std::string imageHtml = imageHtmlForSource(
            "semi-transparent-srgb.png");
        if (!linearImageRuntime.loadDocumentFromString(
                imageHtml,
                imageFixtureDir.string())) {
            std::cerr << "linear image load failed: "
                      << linearImageRuntime.lastError() << "\n";
            return 1;
        }

        uint32_t pendingPixel = 0;
        uint32_t linearPixel = 0;
        uint32_t srgbPixel = 0;
        ok = renderLinearPixel(linearImageRuntime, 20, 20, pendingPixel) && ok;
        waitForDirty(linearImageRuntime);
        ok = renderLinearPixel(linearImageRuntime, 20, 20, linearPixel) && ok;
        ok = renderSrgbPixel(linearImageRuntime, 20, 20, srgbPixel) && ok;

        const unsigned alpha = (linearPixel >> 24u) & 0xFFu;
        const unsigned red = (linearPixel >> 16u) & 0xFFu;
        const unsigned green = (linearPixel >> 8u) & 0xFFu;
        const unsigned blue = linearPixel & 0xFFu;
        const bool colorMatched = alpha >= 253u && alpha <= 255u &&
                                  red >= 47u && red <= 52u &&
                                  green >= 126u && green <= 130u &&
                                  blue >= 124u && blue <= 129u;
        ok = expect(colorMatched,
                    std::string("sRGB bitmap should convert to linear premultiplied pixels; actual=") +
                        std::to_string(red) + "," +
                        std::to_string(green) + "," +
                        std::to_string(blue) + "," +
                        std::to_string(alpha)) && ok;

        const unsigned srgbAlpha = (srgbPixel >> 24u) & 0xFFu;
        const unsigned srgbRed = (srgbPixel >> 16u) & 0xFFu;
        const unsigned srgbGreen = (srgbPixel >> 8u) & 0xFFu;
        const unsigned srgbBlue = srgbPixel & 0xFFu;
        const bool srgbColorMatched = srgbAlpha >= 253u && srgbAlpha <= 255u &&
                                      srgbRed >= 81u && srgbRed <= 85u &&
                                      srgbGreen >= 126u && srgbGreen <= 130u &&
                                      srgbBlue >= 125u && srgbBlue <= 129u;
        ok = expect(srgbColorMatched,
                    std::string("sRGB bitmap should preserve browser-style sRGB compositing; actual=") +
                        std::to_string(srgbRed) + "," +
                        std::to_string(srgbGreen) + "," +
                        std::to_string(srgbBlue) + "," +
                        std::to_string(srgbAlpha)) && ok;
    }

    {
        constexpr int imageCount = 12;
        constexpr int imageSize = 10;
        constexpr int imageGap = 2;
        std::string imageGridHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .photo {
      position: absolute;
      width: 10px;
      height: 10px;
    }
  </style>
</head>
<body>
  <div class="root">
)html";

        for (int i = 0; i < imageCount; ++i) {
            const std::string fileName = "parallel-" + std::to_string(i) + ".png";
            ok = expect(writeRedPngFixture(imageFixtureDir / fileName),
                        "parallel bitmap fixture should be written") && ok;
            imageGridHtml += "<img class=\"photo\" src=\"";
            imageGridHtml += fileName;
            imageGridHtml += "\" style=\"left: ";
            imageGridHtml += std::to_string(i * (imageSize + imageGap));
            imageGridHtml += "px; top: 0px;\">\n";
        }
        imageGridHtml += R"html(
  </div>
</body>
</html>
)html";

        std::atomic_int parallelImageRedraws{0};
        skui::RuntimeOptions parallelImageOptions = options;
        parallelImageOptions.bitmapLoadWorkerCount = 4;
        parallelImageOptions.requestRedraw = [&] {
            parallelImageRedraws.fetch_add(1);
        };
        skui::Runtime parallelImageRuntime(parallelImageOptions);
        parallelImageRuntime.resize(kWidth, kHeight, 1.0f);
        if (!parallelImageRuntime.loadDocumentFromString(imageGridHtml, imageFixtureDir.string())) {
            std::cerr << "parallel image load failed: "
                      << parallelImageRuntime.lastError() << "\n";
            return 1;
        }

        std::vector<uint32_t> parallelPixels;
        ok = renderPixels(parallelImageRuntime, parallelPixels) && ok;
        for (int i = 0; i < imageCount; ++i) {
            const int x = i * (imageSize + imageGap) + imageSize / 2;
            const uint32_t initialPixel = pixelAt(parallelPixels, x, imageSize / 2);
            ok = expect(initialPixel == solidColor(0x00, 0x00, 0x00) || isMostlyRed(initialPixel),
                        "parallel bitmap first render should be empty or already loaded") && ok;
        }

        bool allImagesReady = false;
        for (int retry = 0; retry < 100 && !allImagesReady; ++retry) {
            waitForDirty(parallelImageRuntime);
            ok = renderPixels(parallelImageRuntime, parallelPixels) && ok;
            allImagesReady = true;
            for (int i = 0; i < imageCount; ++i) {
                const int x = i * (imageSize + imageGap) + imageSize / 2;
                if (!isMostlyRed(pixelAt(parallelPixels, x, imageSize / 2))) {
                    allImagesReady = false;
                    break;
                }
            }
        }
        ok = expect(parallelImageRedraws.load() >= imageCount,
                    "parallel bitmap image loads should request redraws") && ok;
        ok = expect(allImagesReady,
                    "parallel bitmap images should all render after async loading") && ok;
    }

    {
        const std::filesystem::path unicodeImageDir = imageFixtureDir / std::filesystem::path(L"中文目录");
        std::filesystem::create_directories(unicodeImageDir, ec);
        const std::filesystem::path unicodeImagePath = unicodeImageDir / std::filesystem::path(L"红色图片.png");
        ok = expect(writeRedPngFixture(unicodeImagePath), "unicode bitmap test fixture should be written") && ok;

        std::atomic_int unicodeImageRedraws{0};
        skui::RuntimeOptions unicodeImageOptions = options;
        unicodeImageOptions.requestRedraw = [&] {
            unicodeImageRedraws.fetch_add(1);
        };
        skui::Runtime unicodeImageRuntime(unicodeImageOptions);
        unicodeImageRuntime.resize(kWidth, kHeight, 1.0f);
        if (!unicodeImageRuntime.loadDocumentFromString(imageHtmlForSource("红色图片.png"),
                                                        utf8PathText(unicodeImageDir))) {
            std::cerr << "unicode image load failed: " << unicodeImageRuntime.lastError() << "\n";
            return 1;
        }
        uint32_t unicodeImageBefore = 0;
        uint32_t unicodeImageAfter = 0;
        ok = renderPixel(unicodeImageRuntime, 20, 20, unicodeImageBefore) && ok;
        waitForDirty(unicodeImageRuntime);
        ok = renderPixel(unicodeImageRuntime, 20, 20, unicodeImageAfter) && ok;
        ok = expect(
                 unicodeImageBefore == solidColor(0x00, 0x00, 0x00) ||
                     isMostlyRed(unicodeImageBefore),
                 "unicode bitmap first render should be pending or ready") &&
             ok;
        ok = expect(unicodeImageRedraws.load() > 0,
                    "unicode bitmap image load should request redraw") && ok;
        ok = expect(isMostlyRed(unicodeImageAfter),
                    "unicode bitmap image should render after loading") && ok;
    }

    {
        const std::filesystem::path swapDir = std::filesystem::temp_directory_path() / "skui_bitmap_swap";
        std::filesystem::create_directories(swapDir);
        ok = expect(writeRedPngFixture(swapDir / "normal.png"),
                    "normal bitmap fixture should be written") && ok;
        ok = expect(writeBluePngFixture(swapDir / "pressed.png"),
                    "pressed bitmap fixture should be written") && ok;

        constexpr std::string_view swapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .button-image {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
    }
  </style>
</head>
<body>
  <div class="root"><img id="buttonImage" class="button-image" src="normal.png"></div>
</body>
</html>
)html";

        skui::RuntimeOptions swapOptions = options;
        swapOptions.assetRoot = utf8PathText(swapDir);
        skui::Runtime swapRuntime(swapOptions);
        swapRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(swapRuntime.loadDocumentFromString(swapHtml, utf8PathText(swapDir)),
                    "bitmap swap document should load") && ok;

        uint32_t swapPixel = 0;
        ok = renderPixel(swapRuntime, 20, 20, swapPixel) && ok;
        ok = expect(
                 swapPixel == solidColor(0x00, 0x00, 0x00) ||
                     isMostlyRed(swapPixel),
                 "initial bitmap first render should be pending or ready") &&
             ok;
        waitForDirty(swapRuntime);
        ok = renderPixel(swapRuntime, 20, 20, swapPixel) && ok;
        ok = expect(isMostlyRed(swapPixel), "initial bitmap should render after async load") && ok;

        ok = expect(swapRuntime.setAttributeById("buttonImage", "src", "pressed.png"),
                    "bitmap src should switch to pending pressed image") && ok;
        ok = renderPixel(swapRuntime, 20, 20, swapPixel) && ok;
        ok = expect(
                 isMostlyRed(swapPixel) || isMostlyBlue(swapPixel),
                 "bitmap switch should draw the current or newly ready image") &&
             ok;
        waitForDirty(swapRuntime);
        ok = renderPixel(swapRuntime, 20, 20, swapPixel) && ok;
        ok = expect(isMostlyBlue(swapPixel),
                    "pending bitmap should replace current image after loading") && ok;

        std::filesystem::remove_all(swapDir);
    }

    {
        const std::filesystem::path hiddenSwapDir =
            std::filesystem::temp_directory_path() / "skui_hidden_bitmap_swap";
        std::filesystem::create_directories(hiddenSwapDir);
        ok = expect(writeRedPngFixture(hiddenSwapDir / "normal.png"),
                    "hidden normal bitmap fixture should be written") && ok;
        ok = expect(writeBluePngFixture(hiddenSwapDir / "active.png"),
                    "hidden active bitmap fixture should be written") && ok;

        constexpr std::string_view hiddenSwapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .menu-item {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
    }
    .menu-image {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 20px;
      height: 20px;
    }
    .active-image {
      display: none;
    }
    .menu-item.active .normal {
      display: none;
    }
    .menu-item.active .active-image {
      display: flex;
    }
  </style>
</head>
<body>
  <div class="root">
    <button id="button" class="menu-item">
      <img class="menu-image normal" src="normal.png">
      <img class="menu-image active-image" src="active.png">
    </button>
  </div>
</body>
</html>
)html";

        std::atomic_int hiddenSwapRedraws{0};
        skui::RuntimeOptions hiddenSwapOptions = options;
        hiddenSwapOptions.assetRoot = utf8PathText(hiddenSwapDir);
        hiddenSwapOptions.requestRedraw = [&] {
            hiddenSwapRedraws.fetch_add(1);
        };
        skui::Runtime hiddenSwapRuntime(hiddenSwapOptions);
        hiddenSwapRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(hiddenSwapRuntime.loadDocumentFromString(hiddenSwapHtml, utf8PathText(hiddenSwapDir)),
                    "hidden bitmap swap document should load") && ok;

        uint32_t hiddenSwapPixel = 0;
        for (int retry = 0; retry < 100 && hiddenSwapRedraws.load() < 2; ++retry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ok = expect(hiddenSwapRedraws.load() >= 2,
                    "hidden and visible bitmap nodes should both request image loads") && ok;
        ok = renderPixel(hiddenSwapRuntime, 20, 20, hiddenSwapPixel) && ok;
        ok = expect(isMostlyRed(hiddenSwapPixel),
                    "visible normal bitmap should render after async load") && ok;
        ok = expect(hiddenSwapRuntime.addClassById("button", "active"),
                    "hidden bitmap swap should switch to active class") && ok;
        ok = renderPixel(hiddenSwapRuntime, 20, 20, hiddenSwapPixel) && ok;
        ok = expect(isMostlyBlue(hiddenSwapPixel),
                    "hidden active bitmap should be ready when it first becomes visible") && ok;

        std::filesystem::remove_all(hiddenSwapDir);
    }

    {
        const std::filesystem::path lazySwapDir =
            std::filesystem::temp_directory_path() / "skui_lazy_hidden_bitmap_swap";
        std::filesystem::create_directories(lazySwapDir);
        ok = expect(writeRedPngFixture(lazySwapDir / "normal.png"),
                    "lazy hidden normal bitmap fixture should be written") && ok;
        ok = expect(writeBluePngFixture(lazySwapDir / "active.png"),
                    "lazy hidden active bitmap fixture should be written") && ok;

        constexpr std::string_view lazySwapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .menu-item {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 20px;
    }
    .menu-image {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 20px;
      height: 20px;
    }
    .active-image {
      display: none;
    }
    .menu-item.active .normal {
      display: none;
    }
    .menu-item.active .active-image {
      display: flex;
    }
  </style>
</head>
<body>
  <div class="root">
    <button id="button" class="menu-item">
      <img class="menu-image normal" src="normal.png">
      <img class="menu-image active-image" src="active.png" loading="lazy">
    </button>
  </div>
</body>
</html>
)html";

        std::atomic_int lazySwapRedraws{0};
        skui::RuntimeOptions lazySwapOptions = options;
        lazySwapOptions.assetRoot = utf8PathText(lazySwapDir);
        lazySwapOptions.requestRedraw = [&] {
            lazySwapRedraws.fetch_add(1);
        };
        skui::Runtime lazySwapRuntime(lazySwapOptions);
        lazySwapRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(lazySwapRuntime.loadDocumentFromString(lazySwapHtml, utf8PathText(lazySwapDir)),
                    "lazy hidden bitmap swap document should load") && ok;

        uint32_t lazySwapPixel = 0;
        for (int retry = 0; retry < 100 && lazySwapRedraws.load() < 1; ++retry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ok = expect(lazySwapRedraws.load() == 1,
                    "lazy hidden bitmap should not request while display none") && ok;
        ok = renderPixel(lazySwapRuntime, 20, 20, lazySwapPixel) && ok;
        ok = expect(isMostlyRed(lazySwapPixel),
                    "lazy swap should render visible normal bitmap after async load") && ok;
        ok = expect(lazySwapRuntime.addClassById("button", "active"),
                    "lazy hidden bitmap swap should switch to active class") && ok;
        ok = renderPixel(lazySwapRuntime, 20, 20, lazySwapPixel) && ok;
        ok = expect(lazySwapPixel == solidColor(0x00, 0x00, 0x00),
                    "lazy hidden active bitmap should not be ready when first shown") && ok;
        bool lazyActiveReady = false;
        for (int retry = 0; retry < 100 && !lazyActiveReady; ++retry) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ok = renderPixel(lazySwapRuntime, 20, 20, lazySwapPixel) && ok;
            lazyActiveReady = isMostlyBlue(lazySwapPixel);
        }
        ok = expect(isMostlyBlue(lazySwapPixel),
                    "lazy hidden active bitmap should render after first visible load") && ok;

        std::filesystem::remove_all(lazySwapDir);
    }

    {
        const std::filesystem::path lazyMarginDir =
            std::filesystem::temp_directory_path() /
            "skui_lazy_bitmap_preload_margin";
        std::filesystem::create_directories(lazyMarginDir);
        ok = expect(writeRedPngFixture(lazyMarginDir / "near.png"),
                    "near lazy bitmap fixture should be written") && ok;
        ok = expect(writeBluePngFixture(lazyMarginDir / "far.png"),
                    "far lazy bitmap fixture should be written") && ok;

        constexpr std::string_view lazyMarginHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      overflow-y: auto;
      background-color: #000000;
    }
    .content {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 140px;
      height: 320px;
    }
    .photo {
      position: absolute;
      left: 0px;
      width: 20px;
      height: 20px;
    }
    .near {
      top: 150px;
    }
    .far {
      top: 250px;
    }
  </style>
</head>
<body>
  <div id="lazy-scroll" class="root">
    <div class="content">
      <img id="near" class="photo near" src="near.png" loading="lazy">
      <img id="far" class="photo far" src="far.png" loading="lazy">
    </div>
  </div>
</body>
</html>
)html";

        skui::RuntimeOptions lazyMarginOptions = options;
        lazyMarginOptions.assetRoot = utf8PathText(lazyMarginDir);
        lazyMarginOptions.lazyImagePreloadMarginViewports = 1.0f;
        skui::Runtime lazyMarginRuntime(lazyMarginOptions);
        lazyMarginRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(
                 lazyMarginRuntime.loadDocumentFromString(
                     lazyMarginHtml,
                     utf8PathText(lazyMarginDir)),
                 "lazy preload margin document should load") &&
             ok;

        const skui::MemoryStats beforeLazyRender =
            lazyMarginRuntime.memoryStats();
        ok = expect(beforeLazyRender.bitmapImages.cacheEntryCount == 0,
                    "lazy bitmaps should not enter the eager request scan") && ok;

        uint32_t lazyMarginPixel = 0;
        ok = renderPixel(lazyMarginRuntime,
                         0,
                         0,
                         lazyMarginPixel) && ok;
        waitForDirty(lazyMarginRuntime);
        const skui::MemoryStats nearLazyStats =
            lazyMarginRuntime.memoryStats();
        ok = expect(
                 nearLazyStats.bitmapImages.cacheEntryCount == 1 &&
                     nearLazyStats.bitmapImages.readyImageCount == 1 &&
                     nearLazyStats.bitmapImages.decodeCount == 1,
                 "lazy bitmap within one viewport margin should preload") &&
             ok;

        ok = expect(lazyMarginRuntime.setScrollOffsetById(
                        "lazy-scroll",
                        0.0f,
                        80.0f),
                    "lazy preload container should scroll") && ok;
        const std::optional<skui::ScrollState> scrolledLazyState =
            lazyMarginRuntime.scrollStateById("lazy-scroll");
        ok = expect(scrolledLazyState.has_value() &&
                        scrolledLazyState->scrollY == 80.0f,
                    "lazy preload container should retain its scroll offset") && ok;
        ok = renderPixel(lazyMarginRuntime,
                         0,
                         0,
                         lazyMarginPixel) && ok;
        waitForDirty(lazyMarginRuntime);
        const skui::MemoryStats bothLazyStats =
            lazyMarginRuntime.memoryStats();
        ok = expect(
                 bothLazyStats.bitmapImages.cacheEntryCount == 2 &&
                     bothLazyStats.bitmapImages.readyImageCount == 2 &&
                     bothLazyStats.bitmapImages.decodeCount == 2,
                 "lazy bitmap should preload after scrolling into the margin") &&
             ok;

        std::filesystem::remove_all(lazyMarginDir);
    }

    {
        const std::filesystem::path lazyBudgetDir =
            std::filesystem::temp_directory_path() /
            "skui_lazy_bitmap_budget_thrash";
        std::filesystem::create_directories(lazyBudgetDir);
        ok = expect(writeRedPngFixture(lazyBudgetDir / "visible-red.png"),
                    "visible red bitmap budget fixture should be written") && ok;
        ok = expect(writeBluePngFixture(lazyBudgetDir / "visible-blue.png"),
                    "visible blue bitmap budget fixture should be written") && ok;
        ok = expect(writeSolidPngFixture(
                        lazyBudgetDir / "prefetch.png",
                        0x00,
                        0xFF,
                        0x00),
                    "prefetch bitmap budget fixture should be written") && ok;

        constexpr std::string_view lazyBudgetHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .viewer {
      position: relative;
      width: 140px;
      height: 40px;
      overflow-y: auto;
      background-color: #000000;
    }
    .content {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 140px;
      height: 180px;
    }
    .photo {
      position: absolute;
      left: 0px;
      width: 20px;
      height: 20px;
    }
    .visible-red {
      top: 0px;
    }
    .visible-blue {
      left: 24px;
      top: 0px;
    }
    .prefetch {
      top: 100px;
    }
  </style>
</head>
<body>
  <div class="viewer">
    <div class="content">
      <img class="photo visible-red" src="visible-red.png" loading="lazy">
      <img class="photo visible-blue" src="visible-blue.png" loading="lazy">
      <img class="photo prefetch" src="prefetch.png" loading="lazy">
    </div>
  </div>
</body>
</html>
)html";

        skui::RuntimeOptions lazyBudgetOptions = options;
        lazyBudgetOptions.assetRoot = utf8PathText(lazyBudgetDir);
        lazyBudgetOptions.bitmapCacheBudgetBytes = 16;
        lazyBudgetOptions.bitmapLoadWorkerCount = 1;
        lazyBudgetOptions.lazyImagePreloadMarginViewports = 1.0f;
        skui::Runtime lazyBudgetRuntime(lazyBudgetOptions);
        lazyBudgetRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(
                 lazyBudgetRuntime.loadDocumentFromString(
                     lazyBudgetHtml,
                     utf8PathText(lazyBudgetDir)),
                 "lazy bitmap budget document should load") &&
             ok;

        std::vector<uint32_t> lazyBudgetPixels;
        for (int retry = 0; retry < 100; ++retry) {
            ok = renderPixels(lazyBudgetRuntime, lazyBudgetPixels) && ok;
            const skui::MemoryStats stats = lazyBudgetRuntime.memoryStats();
            if (stats.bitmapImages.decodeCount >= 3 &&
                isMostlyRed(pixelAt(lazyBudgetPixels, 10, 10)) &&
                isMostlyBlue(pixelAt(lazyBudgetPixels, 34, 10))) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        for (int frame = 0; frame < 6; ++frame) {
            ok = renderPixels(lazyBudgetRuntime, lazyBudgetPixels) && ok;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            (void)lazyBudgetRuntime.dirty();
        }

        const skui::MemoryStats lazyBudgetStats =
            lazyBudgetRuntime.memoryStats();
        ok = expect(isMostlyRed(pixelAt(lazyBudgetPixels, 10, 10)),
                    "visible red bitmap should remain rendered under preload pressure") && ok;
        ok = expect(isMostlyBlue(pixelAt(lazyBudgetPixels, 34, 10)),
                    "visible blue bitmap should remain rendered under preload pressure") && ok;
        ok = expect(
                 lazyBudgetStats.bitmapImages.cacheBytes == 32 &&
                     lazyBudgetStats.bitmapImages.cacheEntryCount == 2 &&
                     lazyBudgetStats.bitmapImages.decodeCount == 3 &&
                     lazyBudgetStats.bitmapImages.evictionCount == 1,
                 "active images may exceed budget without repeatedly decoding an evicted preload") &&
             ok;

        std::filesystem::remove_all(lazyBudgetDir);
    }

    {
        const std::filesystem::path cacheDir = std::filesystem::temp_directory_path() / "skui_bitmap_cache_budget";
        std::filesystem::create_directories(cacheDir);
        const std::filesystem::path redPath = cacheDir / "red.png";
        const std::filesystem::path bluePath = cacheDir / "blue.png";
        ok = expect(writeRedPngFixture(redPath), "red bitmap budget fixture should be written") && ok;
        ok = expect(writeBluePngFixture(bluePath), "blue bitmap budget fixture should be written") && ok;

        constexpr std::string_view budgetHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .photo {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 40px;
      height: 40px;
    }
  </style>
</head>
<body>
  <div class="root"><img id="photo" class="photo" src="red.png"></div>
</body>
</html>
)html";

        skui::RuntimeOptions budgetOptions = options;
        budgetOptions.assetRoot = utf8PathText(cacheDir);
        budgetOptions.bitmapCacheBudgetBytes = 16;
        skui::Runtime budgetRuntime(budgetOptions);
        budgetRuntime.resize(kWidth, kHeight, 1.0f);
        ok = expect(budgetRuntime.loadDocumentFromString(budgetHtml, utf8PathText(cacheDir)),
                    "bitmap cache budget document should load") && ok;

        uint32_t budgetPixel = 0;
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(
                 budgetPixel == solidColor(0x00, 0x00, 0x00) ||
                     isMostlyRed(budgetPixel),
                 "budgeted bitmap first render should be pending or ready") &&
             ok;
        waitForDirty(budgetRuntime);
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(isMostlyRed(budgetPixel), "red bitmap should render after async load") && ok;

        ok = expect(budgetRuntime.setAttributeById("photo", "src", "blue.png"),
                    "bitmap src should switch to blue") && ok;
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(isMostlyRed(budgetPixel),
                    "budgeted bitmap switch should keep drawing current red image") && ok;
        waitForDirty(budgetRuntime);
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(isMostlyBlue(budgetPixel), "blue bitmap should render after async load") && ok;

        ok = expect(budgetRuntime.setAttributeById("photo", "src", "red.png"),
                    "bitmap src should switch back to red") && ok;
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(isMostlyBlue(budgetPixel),
                    "evicted bitmap switch should keep drawing current blue image") && ok;
        waitForDirty(budgetRuntime);
        ok = renderPixel(budgetRuntime, 20, 20, budgetPixel) && ok;
        ok = expect(isMostlyRed(budgetPixel), "evicted red bitmap should render after reload") && ok;

        const skui::MemoryStats budgetStats = budgetRuntime.memoryStats();
        ok = expect(budgetStats.bitmapImages.budgetBytes == 16 &&
                        budgetStats.bitmapImages.cacheBytes == 16 &&
                        budgetStats.bitmapImages.peakCacheBytes == 32,
                    "bitmap memory stats should expose budget, usage, and peak") && ok;
        ok = expect(budgetStats.bitmapImages.cacheEntryCount == 1 &&
                        budgetStats.bitmapImages.displayedImageCount == 1 &&
                        budgetStats.bitmapImages.displayedBytes == 16 &&
                        budgetStats.bitmapImages.readyImageCount == 1,
                    "bitmap memory stats should expose cache and display state") && ok;
        ok = expect(budgetStats.bitmapImages.cacheHitCount > 0 &&
                        budgetStats.bitmapImages.cacheMissCount >= 3 &&
                        budgetStats.bitmapImages.decodeCount >= 3 &&
                        budgetStats.bitmapImages.evictionCount >= 2,
                    "bitmap memory stats should expose runtime cache counters") && ok;

        const std::string budgetReport = budgetRuntime.memoryReport();
        ok = expect(budgetReport.find("SkiaUI Memory Report") !=
                            std::string::npos &&
                        budgetReport.find("Bitmap cache: 16 B / 16 B") !=
                            std::string::npos &&
                        budgetReport.find("DOM nodes:") != std::string::npos,
                    "memory report should format structured runtime statistics") && ok;

        std::filesystem::remove_all(cacheDir);
    }

    {
        constexpr std::string_view imageScrollerShellHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html {
      width: 100%;
      height: 100%;
    }
    body {
      width: 100%;
      height: 100%;
      margin: 0;
    }
    .screen {
      width: 100%;
      height: 100%;
      position: relative;
      background-color: #07111c;
      color: #eef6fc;
      font-size: 16px;
    }
    .toolbar {
      position: absolute;
      left: 8px;
      top: 8px;
      right: 8px;
      height: 30px;
      background-color: #0e1c2b;
      border-color: #80a4c0;
      border-width: 1px;
      border-style: solid;
      border-radius: 4px;
    }
    .title {
      position: absolute;
      left: 6px;
      top: 4px;
      width: 100px;
      height: 18px;
      font-size: 14px;
    }
    .viewer {
      position: absolute;
      left: 8px;
      top: 46px;
      right: 8px;
      bottom: 8px;
      overflow-y: auto;
      background-color: #040b12;
    }
  </style>
</head>
<body>
  <div class="screen">
    <div class="toolbar"><div class="title">Images</div></div>
    <div class="viewer"></div>
  </div>
</body>
</html>
)html";

        skui::Runtime imageScrollerShellRuntime(options);
        imageScrollerShellRuntime.resize(kWidth, kHeight, 1.0f);
        if (!imageScrollerShellRuntime.loadDocumentFromString(imageScrollerShellHtml, "")) {
            std::cerr << "image scroller shell load failed: "
                      << imageScrollerShellRuntime.lastError() << "\n";
            return 1;
        }

        uint32_t toolbarPixel = 0;
        uint32_t viewerPixel = 0;
        ok = renderPixel(imageScrollerShellRuntime, 12, 12, toolbarPixel) && ok;
        ok = renderPixel(imageScrollerShellRuntime, 12, 50, viewerPixel) && ok;
        ok = expect(toolbarPixel != solidColor(0x00, 0x00, 0x00),
                    "image scroller shell toolbar should render on the first frame") && ok;
        ok = expect(viewerPixel != solidColor(0x00, 0x00, 0x00),
                    "image scroller shell viewer should render on the first frame") && ok;
    }

    {
        const std::filesystem::path relayDocument =
            std::filesystem::current_path() / "assets" / "skui_relay_demo" / "relaydesk.html";
        skui::RuntimeOptions relayOptions;
        relayOptions.assetRoot = utf8PathText(relayDocument.parent_path());
        relayOptions.clearColor = SkColorSetRGB(248, 250, 252);
        skui::Runtime relayRuntime(relayOptions);
        relayRuntime.resize(1100, 760, 1.0f);
        ok = expect(relayRuntime.loadDocument(utf8PathText(relayDocument)),
                    "relay demo document should load") && ok;

        constexpr int relayWidth = 1100;
        constexpr int relayHeight = 760;
        std::vector<uint32_t> relayPixels(static_cast<size_t>(relayWidth) *
                                              static_cast<size_t>(relayHeight),
                                          solidColor(248, 250, 252));
        ok = expect(relayRuntime.renderToBgraPixels(relayPixels.data(),
                                                    relayWidth,
                                                    relayHeight,
                                                    static_cast<size_t>(relayWidth) * sizeof(uint32_t),
                                                    1.0f),
                    "relay demo document should render through renderToBgraPixels") && ok;
        ok = expect(pixelAt(relayPixels, relayWidth, 48, 48) != solidColor(248, 250, 252),
                    "relay demo first frame should draw visible content") && ok;
    }

    constexpr std::string_view responsiveHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 100%;
      height: 90px;
      background-color: #000000;
    }
    .half {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 50%;
      height: 30px;
      background-color: #224466;
    }
    .media-box {
      position: absolute;
      left: 0px;
      top: 40px;
      width: 100%;
      height: 30px;
      background-color: #111111;
    }
    @media (max-width: 100px) {
      .media-box {
        background-color: #abcdef;
      }
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="half"></div>
    <div class="media-box"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime responsiveRuntime(options);
    responsiveRuntime.resize(140, 90, 1.0f);
    if (!responsiveRuntime.loadDocumentFromString(responsiveHtml, "")) {
        std::cerr << "responsive load failed: " << responsiveRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t halfInside = 0;
    uint32_t halfOutside = 0;
    uint32_t mediaWide = 0;
    uint32_t mediaNarrow = 0;
    ok = renderPixelAt(responsiveRuntime, 140, 90, 60, 15, halfInside) && ok;
    ok = renderPixelAt(responsiveRuntime, 140, 90, 90, 15, halfOutside) && ok;
    ok = renderPixelAt(responsiveRuntime, 140, 90, 20, 55, mediaWide) && ok;
    responsiveRuntime.resize(80, 90, 1.0f);
    ok = renderPixelAt(responsiveRuntime, 80, 90, 20, 55, mediaNarrow) && ok;
    ok = expect(halfInside == solidColor(0x22, 0x44, 0x66), "percentage width should resolve against parent width") && ok;
    ok = expect(halfOutside == solidColor(0x00, 0x00, 0x00), "percentage width should leave remaining parent area") && ok;
    ok = expect(mediaWide == solidColor(0x11, 0x11, 0x11), "media query should not match wide viewport") && ok;
    ok = expect(mediaNarrow == solidColor(0xAB, 0xCD, 0xEF), "media query should recompute after resize") && ok;

    constexpr std::string_view cursorHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .resize {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 20px;
      height: 60px;
      cursor: ew-resize;
      background-color: #223344;
    }
    .pointer {
      position: absolute;
      left: 50px;
      top: 10px;
      width: 30px;
      height: 30px;
      cursor: pointer;
      background-color: #445566;
    }
    .child {
      width: 20px;
      height: 20px;
      background-color: #667788;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="resize"></div>
    <div class="pointer">
      <div class="child"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime cursorRuntime(options);
    cursorRuntime.resize(kWidth, kHeight, 1.0f);
    if (!cursorRuntime.loadDocumentFromString(cursorHtml, "")) {
        std::cerr << "cursor load failed: " << cursorRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(cursorRuntime, skui::EventType::MouseMove, 15.0f, 20.0f);
    ok = expect(cursorRuntime.cursor() == skui::Cursor::EWResize, "cursor property should expose resize cursor on hover") && ok;
    sendMouse(cursorRuntime, skui::EventType::MouseMove, 55.0f, 15.0f);
    ok = expect(cursorRuntime.cursor() == skui::Cursor::Pointer, "cursor property should inherit to child hit targets") && ok;
    sendMouse(cursorRuntime, skui::EventType::MouseMove, 120.0f, 80.0f);
    ok = expect(cursorRuntime.cursor() == skui::Cursor::Default, "cursor should fall back to default outside styled nodes") && ok;

    constexpr std::string_view batchStyleHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .a {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 10px;
      height: 10px;
      background-color: #111111;
    }
    .b {
      position: absolute;
      left: 20px;
      top: 0px;
      width: 10px;
      height: 10px;
      background-color: #222222;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="box-a" class="a"></div>
    <div id="box-b" class="b"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime batchRuntime(options);
    batchRuntime.resize(kWidth, kHeight, 1.0f);
    if (!batchRuntime.loadDocumentFromString(batchStyleHtml, "")) {
        std::cerr << "batch style load failed: " << batchRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(batchRuntime.setStylesById({{"box-a", "width:30px;height:20px;background-color:#abcdef;"},
                                            {"box-b", "left:60px;width:30px;height:20px;background-color:#778899;"}}),
                "batch style update should report success when at least one id is updated") && ok;
    uint32_t batchA = 0;
    uint32_t batchB = 0;
    ok = renderPixel(batchRuntime, 25, 10, batchA) && ok;
    ok = renderPixel(batchRuntime, 65, 10, batchB) && ok;
    ok = expect(batchA == solidColor(0xAB, 0xCD, 0xEF), "batch style update should apply first node style") && ok;
    ok = expect(batchB == solidColor(0x77, 0x88, 0x99), "batch style update should apply second node style") && ok;

    constexpr std::string_view dropdownHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .hidden {
      display: none;
    }
    .option-selected {
      color: #00ff00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="selected">A</div>
    <div id="arrow">v</div>
    <div id="backdrop" class="hidden"></div>
    <div id="menu" class="hidden">
      <div id="option-0" class="option option-selected">A</div>
      <div id="option-1" class="option">B</div>
      <div id="option-2" class="option">C</div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime dropdownRuntime(options);
    dropdownRuntime.resize(kWidth, kHeight, 1.0f);
    if (!dropdownRuntime.loadDocumentFromString(dropdownHtml, "")) {
        std::cerr << "dropdown load failed: " << dropdownRuntime.lastError() << "\n";
        return 1;
    }
    skui::DropdownState dropdown({
        "selected",
        "arrow",
        "menu",
        "backdrop",
        "option-",
        "hidden",
        "option-selected",
        "^",
        "v",
        3,
    });
    dropdown.setOpen(dropdownRuntime, true);
    ok = expect(dropdown.open(), "dropdown should report open state") && ok;
    ok = expect(!dropdownRuntime.hasClassById("menu", "hidden"),
                "dropdown open should show menu") && ok;
    ok = expect(!dropdownRuntime.hasClassById("backdrop", "hidden"),
                "dropdown open should show backdrop") && ok;
    ok = expect(dropdown.select(dropdownRuntime, 2, "C"), "dropdown should select valid option") && ok;
    ok = expect(dropdown.selectedIndex() == 2, "dropdown should store selected index") && ok;
    ok = expect(dropdownRuntime.hasClassById("menu", "hidden"),
                "dropdown select should close menu") && ok;
    ok = expect(dropdownRuntime.hasClassById("option-2", "option-selected"),
                "dropdown select should mark selected option") && ok;
    ok = expect(!dropdownRuntime.hasClassById("option-0", "option-selected"),
                "dropdown select should clear previous option") && ok;
    ok = expect(!dropdown.select(dropdownRuntime, 9, "invalid"),
                "dropdown should reject out-of-range options") && ok;

    constexpr std::string_view virtualScrollHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .virtual-list {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 70px;
      height: 40px;
      overflow-y: auto;
      overflow-x: auto;
      background-color: #111111;
    }
    .row {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 50px;
      height: 20px;
      background-color: #223344;
      color: #ffffff;
      font-size: 12px;
    }
    .sentinel {
      position: absolute;
      left: 0px;
      top: 80px;
      width: 50px;
      height: 20px;
      background-color: #abcdef;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="virtual-list" class="virtual-list" data-action="virtual-scroll" data-virtual-width="400" data-virtual-height="1000">
      <div id="pool-row" class="row">row 0</div>
    </div>
    <div id="label-a" class="row" style="left:90px;top:10px;background-color:#111111">a</div>
    <div id="label-b" class="row" style="left:90px;top:40px;background-color:#111111">b</div>
  </div>
</body>
</html>
)html";

    skui::Runtime virtualRuntime(options);
    virtualRuntime.resize(kWidth, kHeight, 1.0f);
    float virtualScrollY = -1.0f;
    float virtualScrollX = -1.0f;
    int scrollEvents = 0;
    virtualRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Scroll && event.action == "virtual-scroll") {
            virtualScrollX = event.scrollX;
            virtualScrollY = event.scrollY;
            ++scrollEvents;
        }
    });
    if (!virtualRuntime.loadDocumentFromString(virtualScrollHtml, "")) {
        std::cerr << "virtual scroll load failed: " << virtualRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t virtualScrollbar = 0;
    ok = renderPixel(virtualRuntime, 75, 25, virtualScrollbar) && ok;
    ok = expect(virtualScrollbar == solidColor(0x44, 0xDC, 0xD2), "virtual content height should create a scrollbar without real child height") && ok;
    sendWheel(virtualRuntime, 20.0f, 20.0f, -240.0f);
    ok = expect(scrollEvents == 1, "virtual scroll container should emit a scroll event") && ok;
    ok = expect(virtualScrollY > 0.0f, "scroll event should expose vertical scroll offset") && ok;
    sendWheel(virtualRuntime, 20.0f, 20.0f, -240.0f, true);
    ok = expect(scrollEvents == 2, "virtual horizontal scroll should emit a scroll event") && ok;
    ok = expect(virtualScrollX > 0.0f, "scroll event should expose horizontal scroll offset") && ok;
    ok = expect(virtualRuntime.setTextsById({{"label-a", "updated A"}, {"label-b", "updated B"}}),
                "batch text update should report success") && ok;
    ok = expect(virtualRuntime.setAttributesById({{"virtual-list", "data-virtual-height", "1600"}}),
                "batch attribute update should report success for virtual dimensions") && ok;
    ok = expect(virtualRuntime.setStyleById("pool-row", "position:absolute;left:0px;top:5000px;width:50px;height:20px;background-color:#223344;color:#ffffff;font-size:12px;"),
                "moving a pooled row should report success") && ok;
    ok = expect(virtualRuntime.setAttributesById({{"virtual-list", "data-virtual-height", "1000"}}),
                "resetting virtual height should report success") && ok;
    sendWheel(virtualRuntime, 20.0f, 20.0f, -24000.0f);
    ok = expect(virtualScrollY <= 960.0f, "pooled row position should not expand virtual scroll range") && ok;

    constexpr std::string_view dynamicVirtualListHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 140px;
      background-color: #000000;
    }
    .list {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 90px;
      overflow-y: auto;
      overflow-x: hidden;
      background-color: #111111;
      scrollbar-gutter: stable;
    }
    .content {
      position: relative;
      width: 104px;
      height: 60px;
    }
    .title {
      position: absolute;
      left: 4px;
      top: 4px;
      width: 60px;
      height: 18px;
      background-color: #112233;
    }
    .row {
      position: absolute;
      left: 4px;
      top: 30px;
      width: 60px;
      height: 20px;
      background-color: #223344;
      color: #ffffff;
      font-size: 12px;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="dynamic-list" class="list" data-virtual-height="60">
      <div id="dynamic-content" class="content" style="height: 60px;">
        <div id="dynamic-title" class="title"></div>
        <div id="dynamic-row" class="row" style="display: none;"></div>
      </div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime dynamicVirtualListRuntime(options);
    dynamicVirtualListRuntime.resize(kWidth, kHeight, 1.0f);
    if (!dynamicVirtualListRuntime.loadDocumentFromString(dynamicVirtualListHtml, "")) {
        std::cerr << "dynamic virtual list load failed: "
                  << dynamicVirtualListRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t dynamicVirtualTitle = 0;
    uint32_t dynamicVirtualRow = 0;
    ok = renderPixel(dynamicVirtualListRuntime, 18, 18, dynamicVirtualTitle) && ok;
    ok = expect(dynamicVirtualTitle == solidColor(0x11, 0x22, 0x33),
                "virtual list title should render inside a stable scrollbar container") && ok;
    ok = expect(dynamicVirtualListRuntime.applyUpdates(
                    {{{"dynamic-row",
                       "display:flex;position:absolute;left:4px;top:30px;width:60px;height:20px;"
                       "background-color:#abcdef;color:#ffffff;font-size:12px;"}},
                     {{"dynamic-row", "row 1"}},
                     {{"dynamic-list", "data-virtual-height", "120"},
                      {"dynamic-content", "style", "height: 120px;"}}}),
                "dynamic virtual list should accept batched style, text and attribute updates") && ok;
    ok = renderPixel(dynamicVirtualListRuntime, 18, 46, dynamicVirtualRow) && ok;
    ok = expect(dynamicVirtualRow == solidColor(0xAB, 0xCD, 0xEF),
                "pooled row shown by applyUpdates should render inside a virtual list") && ok;

    skui::VirtualTableGeometry tableGeometry("row-",
                                             "cell-",
                                             "header-",
                                             {{"id", 40}, {"name", 70}, {"type", 50}},
                                             24,
                                             18,
                                             22);
    ok = expect(tableGeometry.contentWidth() == 184, "virtual table geometry should include row gutter width") && ok;
    ok = expect(tableGeometry.contentHeight(10) == 238, "virtual table geometry should include header and row heights") && ok;
    ok = expect(tableGeometry.cellId(2, "name") == "cell-3-name", "virtual table geometry should build pooled cell ids") && ok;

    skui::VirtualWindowState windowState({100, tableGeometry.rowHeight(), tableGeometry.headerHeight(), 8, 3, 1});
    const skui::VirtualWindowFrame windowFrame = windowState.update(44.0f, 88);
    ok = expect(windowFrame.firstItem == 2, "virtual window should calculate first visible item from scroll offset") && ok;
    ok = expect(tableGeometry.rowTop(windowFrame, 0) == 62, "virtual table row top should include header offset") && ok;

    constexpr std::string_view tableAdapterHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 180px;
      height: 120px;
      background-color: #000000;
    }
    .viewport {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 130px;
      height: 70px;
      overflow-y: auto;
      overflow-x: auto;
      background-color: #111111;
    }
    .header,
    .row-bg,
    .row-handle,
    .cell {
      position: absolute;
      height: 20px;
    }
    .header,
    .row-bg {
      background-color: #223344;
    }
    .row-selected {
      background-color: #008877;
    }
    .cell {
      display: flex;
      align-items: center;
      color: #ffffff;
      font-size: 12px;
    }
    .cell-selected {
      background-color: #005555;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="adapter-table" class="viewport">
      <div id="adapter-handle-header" class="header" style="left:0px;top:0px;width:20px"></div>
      <div id="adapter-header-id" class="header" style="left:20px;top:0px;width:40px"></div>
      <div id="adapter-header-name" class="header" style="left:60px;top:0px;width:60px"></div>
      <div id="adapter-row-1-bg" class="row-bg" style="left:0px;top:20px;width:120px"></div>
      <div id="adapter-row-1-handle" class="row-handle" style="left:0px;top:20px;width:20px"></div>
      <div id="adapter-cell-1-id" class="cell" style="left:20px;top:20px;width:40px"></div>
      <div id="adapter-cell-1-name" class="cell" style="left:60px;top:20px;width:60px"></div>
      <div id="adapter-row-2-bg" class="row-bg" style="left:0px;top:40px;width:120px"></div>
      <div id="adapter-row-2-handle" class="row-handle" style="left:0px;top:40px;width:20px"></div>
      <div id="adapter-cell-2-id" class="cell" style="left:20px;top:40px;width:40px"></div>
      <div id="adapter-cell-2-name" class="cell" style="left:60px;top:40px;width:60px"></div>
      <div id="adapter-row-3-bg" class="row-bg" style="left:0px;top:60px;width:120px"></div>
      <div id="adapter-row-3-handle" class="row-handle" style="left:0px;top:60px;width:20px"></div>
      <div id="adapter-cell-3-id" class="cell" style="left:20px;top:60px;width:40px"></div>
      <div id="adapter-cell-3-name" class="cell" style="left:60px;top:60px;width:60px"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime tableAdapterRuntime(options);
    tableAdapterRuntime.resize(180, 120, 1.0f);
    ok = expect(tableAdapterRuntime.loadDocumentFromString(tableAdapterHtml),
                "virtual table adapter document should load") && ok;
    skui::VirtualTableGeometry adapterGeometry("adapter-row-",
                                               "adapter-cell-",
                                               "adapter-header-",
                                               {{"id", 40}, {"name", 60}},
                                               20,
                                               20,
                                               20);
    skui::VirtualTableRenderConfig adapterRenderConfig{
        "adapter-table",
        "adapter-handle-header",
        "row-bg",
        "row-selected",
        "row:",
        "handle:",
        "cell",
        "cell-selected",
        "col-",
    };
    skui::VirtualTableAdapter adapter(adapterGeometry,
                                      {20, adapterGeometry.rowHeight(), adapterGeometry.headerHeight(), 3, 3, 0},
                                      adapterRenderConfig);
    skui::VirtualTableDataSource adapterData;
    adapterData.itemCount = 20;
    adapterData.row = [](const skui::VirtualTableRowContext& context) {
        skui::VirtualTableRowData row;
        row.selected = context.rowIndex == 2;
        return row;
    };
    adapterData.cell = [](const skui::VirtualTableCellContext& context) {
        skui::VirtualTableCellData cell;
        cell.text = std::string(context.columnId) + "-" + std::to_string(context.rowIndex);
        cell.action = "cell:" + std::to_string(context.rowIndex) + ":" + std::string(context.columnId);
        cell.selected = context.rowIndex == 2 && context.columnId == "name";
        return cell;
    };
    ok = expect(adapter.refresh(tableAdapterRuntime, 40.0f, 70, adapterData, true),
                "virtual table adapter should render from a data source") && ok;
    ok = expect(adapter.firstItem() == 2,
                "virtual table adapter should expose the current first row") && ok;
    ok = expect(tableAdapterRuntime.hasClassById("adapter-row-1-bg", "row-selected"),
                "virtual table adapter should apply data-source row selection") && ok;
    ok = expect(tableAdapterRuntime.hasClassById("adapter-cell-1-name", "cell-selected"),
                "virtual table adapter should apply data-source cell selection") && ok;
    std::string adapterAction;
    tableAdapterRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Click) {
            adapterAction = event.action;
        }
    });
    sendMouse(tableAdapterRuntime, skui::EventType::MouseDown, 72.0f, 72.0f);
    sendMouse(tableAdapterRuntime, skui::EventType::MouseUp, 72.0f, 72.0f);
    ok = expect(adapterAction == "cell:2:name",
                "virtual table adapter should route data-source cell action") && ok;

    skui::VirtualTablePanelConfig panelConfig;
    panelConfig.panelLeft = 10;
    panelConfig.minPanelWidth = 60;
    panelConfig.rightGap = 5;
    panelConfig.contentInset = 4;
    panelConfig.minContentWidth = 40;
    panelConfig.toolbarExtraWidth = 2;
    panelConfig.toolbarBaseHeight = 20;
    panelConfig.tableBaseTop = 30;
    panelConfig.tableMinHeight = 15;
    panelConfig.tableBottomGap = 6;
    panelConfig.reservedBottomHeight = 8;
    panelConfig.toolbar = {{30, 30, 30}, 20, 5};
    skui::VirtualTablePanelLayout panelLayout(panelConfig, 90);
    skui::Runtime panelRuntime(options);
    panelRuntime.resize(120, 100, 1.0f);
    ok = expect(panelLayout.update(panelRuntime, 200), "virtual table panel should request initial style render") && ok;
    const skui::VirtualTablePanelFrame firstPanelFrame = panelLayout.frame();
    ok = expect(firstPanelFrame.panelWidth == 105, "virtual table panel should clamp width to viewport") && ok;
    ok = expect(firstPanelFrame.toolbarHeight == 45, "virtual table panel should wrap toolbar controls") && ok;
    ok = expect(firstPanelFrame.tableHeight == 31, "virtual table panel should use remaining table height") && ok;
    panelLayout.markRendered();
    panelRuntime.resize(120, 220, 1.0f);
    ok = expect(!panelLayout.update(panelRuntime, 200), "table height-only resize should not request panel style updates") && ok;
    ok = expect(panelLayout.frame().tableHeight > firstPanelFrame.tableHeight,
                "table height-only resize should still update viewport height for virtual rows") && ok;

    constexpr std::string_view flexWrapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .toolbar {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 64px;
      height: 90px;
      flex-direction: row;
      flex-wrap: wrap;
      align-items: flex-start;
    }
    .tool {
      width: 40px;
      height: 20px;
      margin-right: 8px;
      margin-bottom: 8px;
      background-color: #222222;
    }
    .a {
      background-color: #ff0000;
    }
    .b {
      background-color: #00ff00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="toolbar">
      <div class="tool a"></div>
      <div class="tool b"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime flexWrapRuntime(options);
    flexWrapRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexWrapRuntime.loadDocumentFromString(flexWrapHtml, "")) {
        std::cerr << "flex wrap load failed: " << flexWrapRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t firstRowProbe = 0;
    uint32_t secondRowProbe = 0;
    ok = renderPixel(flexWrapRuntime, 20, 18, firstRowProbe) && ok;
    ok = renderPixel(flexWrapRuntime, 20, 46, secondRowProbe) && ok;
    ok = expect(firstRowProbe == solidColor(0xFF, 0x00, 0x00), "flex-wrap should keep first child on first row") && ok;
    ok = expect(secondRowProbe == solidColor(0x00, 0xFF, 0x00), "flex-wrap should move overflowing child to next row") && ok;

    constexpr std::string_view flexGapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .toolbar {
      position: absolute;
      left: 0px;
      top: 10px;
      width: 140px;
      height: 20px;
      display: flex;
      justify-content: center;
      gap: 10px;
    }
    .tool {
      width: 20px;
      height: 20px;
      background-color: #111111;
    }
    .a {
      background-color: #ff0000;
    }
    .b {
      background-color: #00ff00;
    }
    .c {
      background-color: #0000ff;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="toolbar">
      <div class="tool a"></div>
      <div class="tool b"></div>
      <div class="tool c"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime flexGapRuntime(options);
    flexGapRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexGapRuntime.loadDocumentFromString(flexGapHtml, "")) {
        std::cerr << "flex gap load failed: " << flexGapRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t firstGapProbe = 0;
    uint32_t gapProbe = 0;
    uint32_t secondGapProbe = 0;
    uint32_t thirdGapProbe = 0;
    ok = renderPixel(flexGapRuntime, 40, 18, firstGapProbe) && ok;
    ok = renderPixel(flexGapRuntime, 55, 18, gapProbe) && ok;
    ok = renderPixel(flexGapRuntime, 70, 18, secondGapProbe) && ok;
    ok = renderPixel(flexGapRuntime, 100, 18, thirdGapProbe) && ok;
    ok = expect(firstGapProbe == solidColor(0xFF, 0x00, 0x00),
                "display:flex should default to row and center children") && ok;
    ok = expect(gapProbe == solidColor(0x00, 0x00, 0x00),
                "gap should leave space between row flex children") && ok;
    ok = expect(secondGapProbe == solidColor(0x00, 0xFF, 0x00),
                "second flex child should appear after gap") && ok;
    ok = expect(thirdGapProbe == solidColor(0x00, 0x00, 0xFF),
                "third flex child should appear after second gap") && ok;

    constexpr std::string_view gridCardLayoutHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    * {
      box-sizing: border-box;
    }
    .root {
      width: 140px;
      height: 90px;
      display: flex;
      flex-direction: column;
      background-color: #000000;
    }
    .header {
      height: 20px;
      display: inline-flex;
      align-items: center;
      gap: 4px;
      flex: 0 0 auto;
    }
    .header-item {
      width: 10px;
      height: 10px;
      flex: 0 0 auto;
    }
    .header-a {
      background-color: #ff0000;
    }
    .header-b {
      background-color: #00ff00;
    }
    .grid {
      flex: 1;
      display: grid;
      grid-template-columns: repeat(3, 1fr);
      grid-auto-rows: 1fr;
    }
    .red { background-color: #ff0000; }
    .green { background-color: #00ff00; }
    .blue { background-color: #0000ff; }
    .cyan { background-color: #00ffff; }
    .magenta { background-color: #ff00ff; }
    .yellow { background-color: #ffff00; }
  </style>
</head>
<body>
  <div class="root">
    <div class="header">
      <div class="header-item header-a"></div>
      <div class="header-item header-b"></div>
    </div>
    <div class="grid">
      <div class="red"></div>
      <div class="green"></div>
      <div class="blue"></div>
      <div class="cyan"></div>
      <div class="magenta"></div>
      <div class="yellow"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime gridCardLayoutRuntime(options);
    gridCardLayoutRuntime.resize(kWidth, kHeight, 1.0f);
    if (!gridCardLayoutRuntime.loadDocumentFromString(
            gridCardLayoutHtml,
            "")) {
        std::cerr << "grid card layout load failed: "
                  << gridCardLayoutRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> gridCardLayoutPixels;
    ok = renderPixels(gridCardLayoutRuntime, gridCardLayoutPixels) && ok;
    ok = expect(
        pixelAt(gridCardLayoutPixels, 5, 10) == solidColor(0xFF, 0x00, 0x00) &&
            pixelAt(gridCardLayoutPixels, 19, 10) == solidColor(0x00, 0xFF, 0x00),
        "inline-flex and flex shorthand should keep header items in one row") && ok;
    ok = expect(
        pixelAt(gridCardLayoutPixels, 20, 30) == solidColor(0xFF, 0x00, 0x00) &&
            pixelAt(gridCardLayoutPixels, 70, 30) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(gridCardLayoutPixels, 120, 30) == solidColor(0x00, 0x00, 0xFF),
        "repeat(3, 1fr) should create three equal grid columns") && ok;
    ok = expect(
        pixelAt(gridCardLayoutPixels, 20, 72) == solidColor(0x00, 0xFF, 0xFF) &&
            pixelAt(gridCardLayoutPixels, 70, 72) == solidColor(0xFF, 0x00, 0xFF) &&
            pixelAt(gridCardLayoutPixels, 120, 72) == solidColor(0xFF, 0xFF, 0x00),
        "grid-auto-rows:1fr should distribute remaining height equally") && ok;

    constexpr std::string_view positionedGridItemsHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .grid {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 70px;
      display: grid;
      grid-template-columns: 30px 80px;
      grid-template-rows: 15px 15px 20px;
      column-gap: 10px;
      row-gap: 10px;
      justify-items: center;
    }
    .end {
      grid-column: 2;
      justify-self: end;
      width: 20px;
      height: 10px;
      background-color: #ff0000;
    }
    .center {
      grid-column: 1;
      width: 10px;
      height: 10px;
      background-color: #00ff00;
    }
    .auto {
      justify-self: stretch;
      background-color: #0000ff;
    }
    .span {
      grid-column: 1 / -1;
      justify-self: stretch;
      background-color: #ffff00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="grid">
      <div class="end"></div>
      <div class="center"></div>
      <div class="auto"></div>
      <div class="span"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime positionedGridItemsRuntime(options);
    positionedGridItemsRuntime.resize(kWidth, kHeight, 1.0f);
    if (!positionedGridItemsRuntime.loadDocumentFromString(
            positionedGridItemsHtml,
            "")) {
        std::cerr << "positioned grid items load failed: "
                  << positionedGridItemsRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> positionedGridItemsPixels;
    ok = renderPixels(positionedGridItemsRuntime, positionedGridItemsPixels) && ok;
    ok = expect(
        pixelAt(positionedGridItemsPixels, 25, 15) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(positionedGridItemsPixels, 15, 15) == solidColor(0x00, 0x00, 0x00),
        "justify-items:center should center an explicitly placed grid item") && ok;
    ok = expect(
        pixelAt(positionedGridItemsPixels, 120, 15) == solidColor(0xFF, 0x00, 0x00) &&
            pixelAt(positionedGridItemsPixels, 90, 15) == solidColor(0x00, 0x00, 0x00),
        "grid-column and justify-self:end should place an item at the end of its cell") && ok;
    ok = expect(
        pixelAt(positionedGridItemsPixels, 20, 42) == solidColor(0x00, 0x00, 0xFF) &&
            pixelAt(positionedGridItemsPixels, 20, 30) == solidColor(0x00, 0x00, 0x00) &&
            pixelAt(positionedGridItemsPixels, 60, 42) == solidColor(0x00, 0x00, 0x00),
        "grid-template-rows should size explicit rows around the row gap") && ok;
    ok = expect(
        pixelAt(positionedGridItemsPixels, 20, 70) == solidColor(0xFF, 0xFF, 0x00) &&
            pixelAt(positionedGridItemsPixels, 60, 70) == solidColor(0xFF, 0xFF, 0x00) &&
            pixelAt(positionedGridItemsPixels, 120, 70) == solidColor(0xFF, 0xFF, 0x00),
        "negative grid lines should let grid-column span fixed tracks and their gap") && ok;

    constexpr std::string_view mixedGridTracksHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .metric {
      position: absolute;
      inset: 10px 10px 40px 10px;
      display: grid;
      grid-template-columns: 30px minmax(0, 1fr) auto;
      column-gap: 5px;
    }
    .icon { background-color: #ff0000; }
    .label { background-color: #00ff00; }
    .value {
      width: 20px;
      background-color: #0000ff;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="metric">
      <div class="icon"></div>
      <div class="label"></div>
      <div class="value"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime mixedGridTracksRuntime(options);
    mixedGridTracksRuntime.resize(kWidth, kHeight, 1.0f);
    if (!mixedGridTracksRuntime.loadDocumentFromString(
            mixedGridTracksHtml,
            "")) {
        std::cerr << "mixed grid tracks load failed: "
                  << mixedGridTracksRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> mixedGridTracksPixels;
    ok = renderPixels(mixedGridTracksRuntime, mixedGridTracksPixels) && ok;
    ok = expect(
        pixelAt(mixedGridTracksPixels, 20, 20) == solidColor(0xFF, 0x00, 0x00) &&
            pixelAt(mixedGridTracksPixels, 50, 20) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(mixedGridTracksPixels, 115, 20) == solidColor(0x00, 0x00, 0xFF),
        "fixed, minmax fraction, auto tracks and inset shorthand should share a row") && ok;

    constexpr std::string_view fractionalGridGapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .grid {
      width: 100px;
      display: grid;
      grid-template-columns: minmax(0, 1fr) minmax(0, 1.75fr);
      gap: 10px;
      background: #000000;
    }
    .cell { height: 10px; }
    .red { background: #ff0000; }
    .green { background: #00ff00; }
    .blue { background: #0000ff; }
    .yellow { background: #ffff00; }
  </style>
</head>
<body>
  <div class="grid">
    <div class="cell red"></div>
    <div class="cell green"></div>
    <div class="cell blue"></div>
    <div class="cell yellow"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime fractionalGridGapRuntime(options);
    fractionalGridGapRuntime.resize(kWidth, kHeight, 1.0f);
    if (!fractionalGridGapRuntime.loadDocumentFromString(fractionalGridGapHtml, "")) {
        std::cerr << "fractional grid gap load failed: "
                  << fractionalGridGapRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> fractionalGridGapPixels;
    ok = renderPixels(fractionalGridGapRuntime, fractionalGridGapPixels) && ok;
    ok = expect(pixelAt(fractionalGridGapPixels, 10, 5) == solidColor(0xFF, 0x00, 0x00) &&
                    pixelAt(fractionalGridGapPixels, 50, 5) == solidColor(0x00, 0xFF, 0x00) &&
                    pixelAt(fractionalGridGapPixels, 10, 25) == solidColor(0x00, 0x00, 0xFF) &&
                    pixelAt(fractionalGridGapPixels, 50, 25) == solidColor(0xFF, 0xFF, 0x00),
                "fractional grid tracks should subtract gaps and keep logical rows together") &&
         ok;

    constexpr std::string_view mixedGridNoWrapHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .grid {
      width: 140px;
      display: grid;
      grid-template-columns: minmax(0, 1fr) repeat(2, 20px) 30px;
      column-gap: 5px;
      background: #000000;
    }
    .cell { height: 10px; }
    .fill { width: 100%; min-width: 0; background: #ff0000; }
    .green { background: #00ff00; }
    .blue { background: #0000ff; }
    .yellow { background: #ffff00; }
  </style>
</head>
<body>
  <div class="grid">
    <div class="cell fill"></div>
    <div class="cell green"></div>
    <div class="cell blue"></div>
    <div class="cell yellow"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime mixedGridNoWrapRuntime(options);
    mixedGridNoWrapRuntime.resize(kWidth, kHeight, 1.0f);
    if (!mixedGridNoWrapRuntime.loadDocumentFromString(mixedGridNoWrapHtml, "")) {
        std::cerr << "mixed grid no-wrap load failed: "
                  << mixedGridNoWrapRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> mixedGridNoWrapPixels;
    ok = renderPixels(mixedGridNoWrapRuntime, mixedGridNoWrapPixels) && ok;
    ok = expect(pixelAt(mixedGridNoWrapPixels, 10, 5) == solidColor(0xFF, 0x00, 0x00) &&
                    pixelAt(mixedGridNoWrapPixels, 65, 5) == solidColor(0x00, 0xFF, 0x00) &&
                    pixelAt(mixedGridNoWrapPixels, 90, 5) == solidColor(0x00, 0x00, 0xFF) &&
                    pixelAt(mixedGridNoWrapPixels, 120, 5) == solidColor(0xFF, 0xFF, 0x00),
                "mixed grid tracks should not wrap a percentage-width child onto extra rows") &&
         ok;

    constexpr std::string_view flexAutomaticMinHeightHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 100px;
      height: 50px;
      display: flex;
      flex-direction: column;
      background: #000000;
    }
    .section { display: flex; flex-direction: column; }
    .content { height: 40px; flex: 0 0 auto; }
    .red { background: #ff0000; }
    .blue { background: #0000ff; }
  </style>
</head>
<body>
  <div class="root">
    <section class="section"><div class="content red"></div></section>
    <section class="section"><div class="content blue"></div></section>
  </div>
</body>
</html>
)html";

    skui::Runtime flexAutomaticMinHeightRuntime(options);
    flexAutomaticMinHeightRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexAutomaticMinHeightRuntime.loadDocumentFromString(flexAutomaticMinHeightHtml, "")) {
        std::cerr << "flex automatic min-height load failed: "
                  << flexAutomaticMinHeightRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> flexAutomaticMinHeightPixels;
    ok = renderPixels(flexAutomaticMinHeightRuntime, flexAutomaticMinHeightPixels) && ok;
    ok = expect(pixelAt(flexAutomaticMinHeightPixels, 5, 30) == solidColor(0xFF, 0x00, 0x00) &&
                    pixelAt(flexAutomaticMinHeightPixels, 5, 45) == solidColor(0x00, 0x00, 0xFF),
                "column flex items should preserve their automatic content min-height") &&
         ok;

    constexpr std::string_view relayCssCompatibilityHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    :root {
      font-size: 10px;
      --surface: #123456;
      --accent: #00ff00;
    }
    .root {
      position: relative;
      width: 14rem;
      height: 9rem;
      background: var(--surface);
    }
    .circle {
      position: absolute;
      left: 1rem;
      top: 1rem;
      width: 2rem;
      height: 2rem;
      border-radius: 50%;
      background: var(--accent);
    }
    .fallback {
      position: absolute;
      left: 4rem;
      top: 1rem;
      width: 2rem;
      height: 2rem;
      background: var(--missing, #ff0000);
    }
    .right-text {
      position: absolute;
      left: 4rem;
      top: 4rem;
      width: 8rem;
      height: 2rem;
      overflow: hidden;
      color: #ffffff;
      font-size: 1rem;
      line-height: 1.2;
      text-align: right;
      text-overflow: ellipsis;
      white-space: nowrap;
    }
    progress {
      position: absolute;
      left: 1rem;
      top: 7rem;
      width: 6rem;
      height: 1rem;
      accent-color: var(--accent);
    }
    .ellipsis {
      position: absolute;
      left: 8rem;
      top: 7rem;
      width: 5rem;
      height: 1rem;
      overflow: hidden;
      color: #ffffff;
      font-size: 1rem;
      text-overflow: ellipsis;
      white-space: nowrap;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="circle"></div>
    <div class="fallback"></div>
    <div class="right-text">Hi</div>
    <progress value="50" max="100"></progress>
    <div class="ellipsis">AA&#160;&#160;&#160;&#160;&#160;&#160;&#160;&#160;&#160;&#160;&#160;&#160;ZZ</div>
  </div>
</body>
</html>
)html";

    skui::Runtime relayCssCompatibilityRuntime(options);
    relayCssCompatibilityRuntime.resize(kWidth, kHeight, 1.0f);
    if (!relayCssCompatibilityRuntime.loadDocumentFromString(relayCssCompatibilityHtml, "")) {
        std::cerr << "relay CSS compatibility load failed: "
                  << relayCssCompatibilityRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> relayCssCompatibilityPixels;
    ok = renderPixels(relayCssCompatibilityRuntime, relayCssCompatibilityPixels) && ok;
    ok = expect(pixelAt(relayCssCompatibilityPixels, 5, 5) == solidColor(0x12, 0x34, 0x56) &&
                    pixelAt(relayCssCompatibilityPixels, 20, 20) == solidColor(0x00, 0xFF, 0x00),
                ":root variables and rem lengths should resolve before layout") &&
         ok;
    ok = expect(pixelAt(relayCssCompatibilityPixels, 10, 10) == solidColor(0x12, 0x34, 0x56) &&
                    pixelAt(relayCssCompatibilityPixels, 45, 15) == solidColor(0xFF, 0x00, 0x00),
                "percentage radii and var() fallbacks should render") &&
         ok;
    ok = expect(countBrightPixels(relayCssCompatibilityPixels, 40, 40, 75, 60) == 0 &&
                    countBrightPixels(relayCssCompatibilityPixels, 95, 40, 120, 60) > 4,
                "text-align:right should align ordinary text without display:flex") &&
         ok;
    ok = expect(pixelAt(relayCssCompatibilityPixels, 20, 75) == solidColor(0x00, 0xFF, 0x00),
                "accent-color should control progress fill color") &&
         ok;
    ok = expect(countBrightPixels(relayCssCompatibilityPixels, 110, 70, 130, 82) > 2,
                "nowrap text-overflow should draw an ellipsis inside the clip") &&
         ok;

    constexpr std::string_view relayGridRowsHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .grid {
      width: 140px;
      height: 90px;
      display: grid;
      grid-template-rows: 10px minmax(0, 1fr) 20px;
    }
    .header { background: #ff0000; }
    .content { background: #00ff00; }
    .footer { background: #0000ff; }
  </style>
</head>
<body>
  <div class="grid">
    <div class="header"></div>
    <div class="content"></div>
    <div class="footer"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime relayGridRowsRuntime(options);
    relayGridRowsRuntime.resize(kWidth, kHeight, 1.0f);
    if (!relayGridRowsRuntime.loadDocumentFromString(relayGridRowsHtml, "")) {
        std::cerr << "relay grid rows load failed: " << relayGridRowsRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> relayGridRowsPixels;
    ok = renderPixels(relayGridRowsRuntime, relayGridRowsPixels) && ok;
    ok = expect(pixelAt(relayGridRowsPixels, 70, 5) == solidColor(0xFF, 0x00, 0x00) &&
                    pixelAt(relayGridRowsPixels, 70, 40) == solidColor(0x00, 0xFF, 0x00) &&
                    pixelAt(relayGridRowsPixels, 70, 80) == solidColor(0x00, 0x00, 0xFF),
                "row-only grids should allocate mixed auto/fraction rows vertically") &&
         ok;

    constexpr std::string_view relayGridRowSpanHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .grid {
      width: 120px;
      height: 50px;
      display: grid;
      grid-template-columns: 30px minmax(0, 1fr) auto;
      grid-template-rows: 20px 20px 10px;
      align-items: center;
    }
    .icon {
      grid-row: span 2;
      width: 30px;
      height: 40px;
      background: #ff0000;
    }
    .name {
      width: 50px;
      height: 10px;
      background: #00ff00;
    }
    .sub {
      width: 50px;
      height: 10px;
      background: #0000ff;
    }
    .percent {
      grid-column: 3;
      grid-row: 1 / span 2;
      width: 40px;
      height: 10px;
      background: #ffff00;
    }
    .progress {
      grid-column: 2 / 4;
      width: 90px;
      height: 10px;
      background: #ff00ff;
    }
  </style>
</head>
<body>
  <div class="grid">
    <div class="icon"></div>
    <div class="name"></div>
    <div class="sub"></div>
    <div class="percent"></div>
    <div class="progress"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime relayGridRowSpanRuntime(options);
    relayGridRowSpanRuntime.resize(kWidth, kHeight, 1.0f);
    if (!relayGridRowSpanRuntime.loadDocumentFromString(relayGridRowSpanHtml, "")) {
        std::cerr << "relay grid row span load failed: " << relayGridRowSpanRuntime.lastError()
                  << "\n";
        return 1;
    }
    std::vector<uint32_t> relayGridRowSpanPixels;
    ok = renderPixels(relayGridRowSpanRuntime, relayGridRowSpanPixels) && ok;
    ok = expect(pixelAt(relayGridRowSpanPixels, 15, 30) == solidColor(0xFF, 0x00, 0x00) &&
                    pixelAt(relayGridRowSpanPixels, 55, 10) == solidColor(0x00, 0xFF, 0x00) &&
                    pixelAt(relayGridRowSpanPixels, 55, 30) == solidColor(0x00, 0x00, 0xFF) &&
                    pixelAt(relayGridRowSpanPixels, 100, 20) == solidColor(0xFF, 0xFF, 0x00) &&
                    pixelAt(relayGridRowSpanPixels, 55, 45) == solidColor(0xFF, 0x00, 0xFF),
                "grid-row should reserve and align explicit row spans") &&
         ok;

    constexpr std::string_view shadowHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .card {
      position: absolute;
      left: 20px;
      top: 20px;
      width: 40px;
      height: 30px;
      background-color: #223344;
      box-shadow:
        8px 0 0 #ff0000,
        inset 0 0 0 4px #00ff00;
    }
    .filtered {
      position: absolute;
      left: 90px;
      top: 20px;
      width: 10px;
      height: 10px;
      background-color: #0000ff;
      filter: drop-shadow(12px 0 0 #ff0000);
    }
    .shadow-text {
      position: absolute;
      left: 10px;
      top: 60px;
      width: 30px;
      height: 24px;
      color: #ffffff;
      font-size: 20px;
      text-shadow: 5px 0 0 #ff0000;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="card"></div>
    <div class="filtered"></div>
    <span class="shadow-text">I</span>
  </div>
</body>
</html>
)html";

    skui::Runtime shadowRuntime(options);
    shadowRuntime.resize(kWidth, kHeight, 1.0f);
    if (!shadowRuntime.loadDocumentFromString(shadowHtml, "")) {
        std::cerr << "shadow CSS load failed: "
                  << shadowRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> shadowPixels;
    ok = renderPixels(shadowRuntime, shadowPixels) && ok;
    ok = expect(
        pixelAt(shadowPixels, 21, 35) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(shadowPixels, 40, 35) == solidColor(0x22, 0x33, 0x44) &&
            pixelAt(shadowPixels, 64, 35) == solidColor(0xFF, 0x00, 0x00),
        "box-shadow should paint multiple outer and inset layers") && ok;
    ok = expect(
        pixelAt(shadowPixels, 94, 24) == solidColor(0x00, 0x00, 0xFF) &&
            pixelAt(shadowPixels, 106, 24) == solidColor(0xFF, 0x00, 0x00),
        "drop-shadow filter should preserve content and paint its shadow") && ok;
    int redTextShadowPixels = 0;
    for (int y = 60; y < 84; ++y) {
        for (int x = 10; x < 40; ++x) {
            const uint32_t color = pixelAt(shadowPixels, x, y);
            const unsigned red = (color >> 16u) & 0xFFu;
            const unsigned green = (color >> 8u) & 0xFFu;
            const unsigned blue = color & 0xFFu;
            if (red > 160u && green < 80u && blue < 80u) {
                ++redTextShadowPixels;
            }
        }
    }
    ok = expect(redTextShadowPixels > 0,
                "text-shadow should paint a colored offset glyph") && ok;

    constexpr std::string_view layeredGradientHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .layered-gradient {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 60px;
      height: 40px;
      background:
        linear-gradient(135deg, transparent 35%, #ff0000 65%),
        radial-gradient(circle at 0% 0%, #0000ff 0%, transparent 45%);
    }
    .tiled-gradient {
      position: absolute;
      left: 80px;
      top: 10px;
      width: 50px;
      height: 50px;
      background-image:
        linear-gradient(#ff0000 1px, transparent 1px),
        linear-gradient(90deg, #00ff00 1px, transparent 1px);
      background-size: 10px 10px;
    }
    .three-stop-gradient {
      position: absolute;
      left: 10px;
      top: 60px;
      width: 120px;
      height: 20px;
      background: linear-gradient(
        90deg,
        #ff0000 0%,
        #00ff00 50%,
        #0000ff 100%
      );
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="layered-gradient"></div>
    <div class="tiled-gradient"></div>
    <div class="three-stop-gradient"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime layeredGradientRuntime(options);
    layeredGradientRuntime.resize(kWidth, kHeight, 1.0f);
    if (!layeredGradientRuntime.loadDocumentFromString(
            layeredGradientHtml,
            "")) {
        std::cerr << "layered gradient load failed: "
                  << layeredGradientRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t radialOriginPixel = 0;
    uint32_t angledEndPixel = 0;
    std::vector<uint32_t> layeredGradientPixels;
    ok = renderPixels(layeredGradientRuntime, layeredGradientPixels) && ok;
    ok = renderPixel(
        layeredGradientRuntime,
        11,
        11,
        radialOriginPixel) && ok;
    ok = renderPixel(
        layeredGradientRuntime,
        68,
        48,
        angledEndPixel) && ok;
    ok = expect(
        isMostlyBlue(radialOriginPixel),
        "positioned radial gradient should paint below a transparent top layer") && ok;
    ok = expect(
        isMostlyRed(angledEndPixel),
        "angled top gradient and color stops should paint the opposite corner") && ok;
    ok = expect(
        isMostlyRed(pixelAt(layeredGradientPixels, 85, 10)) &&
            isMostlyRed(pixelAt(layeredGradientPixels, 85, 20)) &&
            pixelAt(layeredGradientPixels, 85, 15) == solidColor(0x00, 0x00, 0x00),
        "pixel gradient stops and background-size should repeat axis-aligned grid lines") && ok;
    ok = expect(
        isMostlyRed(pixelAt(layeredGradientPixels, 12, 70)) &&
            isMostlyGreen(pixelAt(layeredGradientPixels, 70, 70)) &&
            isMostlyBlue(pixelAt(layeredGradientPixels, 128, 70)),
        "multi-stop gradient colors should remain valid until Skia creates the shader") && ok;

    constexpr std::string_view pseudoElementHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .items {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 30px;
      display: grid;
      grid-template-columns: repeat(3, 1fr);
    }
    .item {
      position: relative;
      background-color: #112233;
    }
    .item:nth-child(3n+1) {
      background-color: #00ff00;
    }
    .item:not(:nth-child(3n))::after {
      content: "";
      position: absolute;
      right: 0px;
      top: 5px;
      width: 2px;
      height: 20px;
      background-color: #ffffff;
    }
    .card {
      position: absolute;
      left: 10px;
      top: 50px;
      width: 30px;
      height: 30px;
      background-color: #00ff00;
    }
    .card::before {
      content: "";
      position: absolute;
      inset: 4px;
      background-color: #ff0000;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="items">
      <div class="item"></div>
      <div class="item"></div>
      <div class="item"></div>
    </div>
    <div class="card"></div>
  </div>
</body>
</html>
)html";

    skui::Runtime pseudoElementRuntime(options);
    pseudoElementRuntime.resize(kWidth, kHeight, 1.0f);
    if (!pseudoElementRuntime.loadDocumentFromString(
            pseudoElementHtml,
            "")) {
        std::cerr << "pseudo-element CSS load failed: "
                  << pseudoElementRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> pseudoElementPixels;
    ok = renderPixels(pseudoElementRuntime, pseudoElementPixels) && ok;
    ok = expect(
        pixelAt(pseudoElementPixels, 20, 20) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(pseudoElementPixels, 60, 20) == solidColor(0x11, 0x22, 0x33),
        "nth-child An+B selectors should style the matching grid item") && ok;
    ok = expect(
        pixelAt(pseudoElementPixels, 48, 20) == solidColor(0xFF, 0xFF, 0xFF) &&
            pixelAt(pseudoElementPixels, 88, 20) == solidColor(0xFF, 0xFF, 0xFF) &&
            pixelAt(pseudoElementPixels, 128, 20) == solidColor(0x11, 0x22, 0x33),
        ":not(), nth-child(), and ::after should paint only the first two separators") && ok;
    ok = expect(
        pixelAt(pseudoElementPixels, 11, 51) == solidColor(0x00, 0xFF, 0x00) &&
            pixelAt(pseudoElementPixels, 15, 55) == solidColor(0xFF, 0x00, 0x00),
        "absolutely positioned ::before should honor inset shorthand") && ok;

    constexpr std::string_view textAlignmentHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    selectable {
      position: absolute;
      left: 10px;
      width: 100px;
      height: 32px;
      color: #ffffff;
      font-size: 16px;
      font-weight: bold;
      align-items: center;
      justify-content: center;
    }
    .normal {
      top: 8px;
    }
    .flex {
      top: 48px;
      display: flex;
    }
  </style>
</head>
<body>
  <div class="root">
    <selectable class="normal">Hi</selectable>
    <selectable class="flex">Hi</selectable>
  </div>
</body>
</html>
)html";

    skui::Runtime textAlignmentRuntime(options);
    textAlignmentRuntime.resize(kWidth, kHeight, 1.0f);
    if (!textAlignmentRuntime.loadDocumentFromString(textAlignmentHtml, "")) {
        std::cerr << "text alignment load failed: " << textAlignmentRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> textAlignmentPixels;
    ok = renderPixels(textAlignmentRuntime, textAlignmentPixels) && ok;
    const int normalLeftText =
        countBrightPixels(textAlignmentPixels, 10, 8, 38, 24);
    const int normalCenteredText =
        countBrightPixels(textAlignmentPixels, 50, 20, 82, 36);
    const int flexLeftText =
        countBrightPixels(textAlignmentPixels, 10, 48, 38, 64);
    const int flexCenteredText =
        countBrightPixels(textAlignmentPixels, 50, 60, 82, 84);
    ok = expect(normalLeftText > 8 && normalCenteredText == 0,
                "align-items and justify-content should not align ordinary text without display:flex") && ok;
    ok = expect(flexCenteredText > 8 && flexLeftText == 0,
                "display:flex should align own text content") && ok;

    constexpr std::string_view scrollHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .vertical {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 50px;
      height: 40px;
      overflow-y: auto;
      overflow-x: hidden;
      background-color: #111111;
    }
    .top {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 50px;
      height: 20px;
      background-color: #223344;
    }
    .bottom {
      position: absolute;
      left: 0px;
      top: 60px;
      width: 50px;
      height: 40px;
      background-color: #abcdef;
    }
    .horizontal {
      position: absolute;
      left: 80px;
      top: 10px;
      width: 40px;
      height: 40px;
      overflow-x: auto;
      overflow-y: hidden;
      background-color: #111111;
    }
    .wide {
      position: absolute;
      left: 70px;
      top: 0px;
      width: 40px;
      height: 40px;
      background-color: #778899;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="vertical" class="vertical" data-action="vertical-scroll">
      <div id="top" class="top"></div>
      <div id="bottom" class="bottom"></div>
    </div>
    <div id="horizontal" class="horizontal" data-action="horizontal-scroll">
      <div class="wide"></div>
    </div>
  </div>
</body>
</html>
)html";

    std::atomic_int scrollRedrawRequests{0};
    skui::RuntimeOptions scrollOptions = options;
    scrollOptions.requestRedraw = [&] {
        scrollRedrawRequests.fetch_add(1);
    };
    skui::Runtime scrollRuntime(scrollOptions);
    scrollRuntime.resize(kWidth, kHeight, 1.0f);
    if (!scrollRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "scroll load failed: " << scrollRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t verticalInitial = 0;
    uint32_t verticalClipped = 0;
    uint32_t verticalWheelFirstFrame = 0;
    uint32_t verticalScrolled = 0;
    uint32_t horizontalInitial = 0;
    uint32_t horizontalScrolled = 0;
    uint32_t verticalScrollbar = 0;
    uint32_t horizontalScrollbar = 0;
    uint32_t verticalTrackScrolled = 0;
    ok = renderPixel(scrollRuntime, 20, 20, verticalInitial) && ok;
    ok = renderPixel(scrollRuntime, 20, 45, verticalClipped) && ok;
    ok = renderPixel(scrollRuntime, 55, 25, verticalScrollbar) && ok;
    ok = renderPixel(scrollRuntime, 100, 45, horizontalScrollbar) && ok;
    sendWheel(scrollRuntime, 20.0f, 20.0f, -240.0f);
    ok = renderPixel(scrollRuntime, 20, 20, verticalWheelFirstFrame) && ok;
    ok = expect(verticalWheelFirstFrame == solidColor(0xAB, 0xCD, 0xEF),
                "mouse wheel should immediately map its delta to scroll offset") &&
         ok;
    ok = expect(scrollRedrawRequests.load() == 0,
                "direct wheel scrolling should not request animation frames") &&
         ok;
    ok = renderAfterScroll(scrollRuntime) && ok;
    ok = renderPixel(scrollRuntime, 20, 20, verticalScrolled) && ok;
    ok = renderPixel(scrollRuntime, 90, 20, horizontalInitial) && ok;
    sendWheel(scrollRuntime, 90.0f, 20.0f, -240.0f, true);
    ok = renderAfterScroll(scrollRuntime) && ok;
    ok = renderPixel(scrollRuntime, 90, 20, horizontalScrolled) && ok;
    sendMouse(scrollRuntime, skui::EventType::MouseDown, 55.0f, 45.0f);
    sendMouse(scrollRuntime, skui::EventType::MouseUp, 55.0f, 45.0f);
    ok = renderPixel(scrollRuntime, 20, 20, verticalTrackScrolled) && ok;
    ok = expect(verticalInitial == solidColor(0x22, 0x33, 0x44), "scroll container should show initial child content") && ok;
    ok = expect(verticalClipped == solidColor(0x11, 0x11, 0x11), "overflow-y container should clip offscreen children") && ok;
    ok = expect(verticalScrollbar == solidColor(0x45, 0xDE, 0xD5), "overflow-y container should render a vertical scrollbar thumb") && ok;
    ok = expect(horizontalScrollbar == solidColor(0x44, 0xDC, 0xD2), "overflow-x container should render a horizontal scrollbar thumb") && ok;
    ok = expect(verticalScrolled == solidColor(0xAB, 0xCD, 0xEF), "mouse wheel should scroll vertical overflow content") && ok;
    ok = expect(horizontalInitial == solidColor(0x11, 0x11, 0x11), "overflow-x container should clip horizontal children before scrolling") && ok;
    ok = expect(horizontalScrolled == solidColor(0x77, 0x88, 0x99), "Shift+mouse wheel should scroll horizontal overflow content") && ok;
    ok = expect(verticalTrackScrolled == solidColor(0xAB, 0xCD, 0xEF), "clicking vertical scrollbar track should update scroll position") && ok;

    std::vector<skui::ElementEvent> programmaticScrollEvents;
    skui::RuntimeOptions programmaticScrollOptions = options;
    programmaticScrollOptions.onElementEvent = [&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Scroll) {
            programmaticScrollEvents.push_back(event);
        }
    };
    skui::Runtime programmaticScrollRuntime(programmaticScrollOptions);
    programmaticScrollRuntime.resize(kWidth, kHeight, 1.0f);
    if (!programmaticScrollRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "programmatic scroll load failed: "
                  << programmaticScrollRuntime.lastError() << "\n";
        return 1;
    }

    const std::optional<skui::ScrollState> initialVerticalState =
        programmaticScrollRuntime.scrollStateById("vertical");
    ok = expect(initialVerticalState.has_value(),
                "scrollStateById should expose scroll containers") && ok;
    if (initialVerticalState) {
        ok = expect(initialVerticalState->scrollY == 0.0f &&
                        initialVerticalState->maxScrollY == 60.0f &&
                        initialVerticalState->viewportHeight == 40.0f &&
                        initialVerticalState->contentHeight == 100.0f,
                    "scroll state should include offsets, range, viewport, and content") && ok;
    }
    ok = expect(!programmaticScrollRuntime.scrollStateById("top").has_value(),
                "scrollStateById should reject non-scroll containers") && ok;
    ok = expect(!programmaticScrollRuntime.scrollStateById("missing").has_value(),
                "scrollStateById should reject missing ids") && ok;

    ok = expect(programmaticScrollRuntime.setScrollOffsetById("vertical", 0.0f, 1000.0f),
                "setScrollOffsetById should accept a scroll container") && ok;
    const std::optional<skui::ScrollState> clampedVerticalState =
        programmaticScrollRuntime.scrollStateById("vertical");
    ok = expect(clampedVerticalState && clampedVerticalState->scrollY == 60.0f,
                "setScrollOffsetById should clamp to the maximum range") && ok;
    ok = expect(programmaticScrollEvents.size() == 1 &&
                    programmaticScrollEvents.back().id == "vertical" &&
                    programmaticScrollEvents.back().scrollY == 60.0f,
                "programmatic offset changes should emit a Scroll event") && ok;

    ok = expect(programmaticScrollRuntime.setScrollOffsetById("vertical", 0.0f, 60.0f),
                "setting the current scroll offset should still succeed") && ok;
    ok = expect(programmaticScrollEvents.size() == 1,
                "unchanged programmatic offsets should not emit Scroll events") && ok;

    ok = expect(programmaticScrollRuntime.scrollById("vertical", 0.0f, -15.0f),
                "scrollById should accept relative offsets") && ok;
    const std::optional<skui::ScrollState> relativeVerticalState =
        programmaticScrollRuntime.scrollStateById("vertical");
    ok = expect(relativeVerticalState && relativeVerticalState->scrollY == 45.0f,
                "scrollById should update the current offset") && ok;
    ok = expect(!programmaticScrollRuntime.setScrollOffsetById(
                    "vertical",
                    std::numeric_limits<float>::infinity(),
                    0.0f),
                "programmatic scrolling should reject non-finite offsets") && ok;
    ok = expect(!programmaticScrollRuntime.scrollById("top", 0.0f, 10.0f),
                "scrollById should reject non-scroll containers") && ok;

    ok = programmaticScrollRuntime.setScrollOffsetById("vertical", 0.0f, 0.0f) && ok;
    const size_t eventsBeforeIntoView = programmaticScrollEvents.size();
    ok = expect(programmaticScrollRuntime.scrollIntoViewById("bottom"),
                "scrollIntoViewById should accept an existing element") && ok;
    const std::optional<skui::ScrollState> intoViewState =
        programmaticScrollRuntime.scrollStateById("vertical");
    ok = expect(intoViewState && intoViewState->scrollY == 60.0f,
                "scrollIntoViewById should reveal an element using nearest alignment") && ok;
    ok = expect(programmaticScrollEvents.size() == eventsBeforeIntoView + 1,
                "scrollIntoViewById should emit Scroll for the changed ancestor") && ok;
    ok = expect(programmaticScrollRuntime.scrollIntoViewById("bottom"),
                "scrollIntoViewById should succeed when the element is already visible") && ok;
    ok = expect(programmaticScrollEvents.size() == eventsBeforeIntoView + 1,
                "already visible elements should not emit duplicate Scroll events") && ok;
    ok = expect(!programmaticScrollRuntime.scrollIntoViewById("missing"),
                "scrollIntoViewById should reject missing ids") && ok;

    std::vector<float> batchedBottomScrollEvents;
    skui::RuntimeOptions batchedBottomScrollOptions = options;
    batchedBottomScrollOptions.onElementEvent =
        [&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Scroll) {
                batchedBottomScrollEvents.push_back(event.scrollY);
            }
        };
    skui::Runtime batchedBottomScrollRuntime(batchedBottomScrollOptions);
    batchedBottomScrollRuntime.resize(kWidth, kHeight, 1.0f);
    if (!batchedBottomScrollRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "batched bottom scroll load failed: "
                  << batchedBottomScrollRuntime.lastError() << "\n";
        return 1;
    }
    batchedBottomScrollRuntime.beginUpdate();
    ok = expect(
             batchedBottomScrollRuntime.setStyleById("bottom", "top: 160px;"),
             "batched bottom scroll should accept content growth") &&
         ok;
    ok = expect(batchedBottomScrollRuntime.scrollToBottomById("vertical"),
                "scrollToBottomById should accept a vertical scroll container") &&
         ok;
    const std::optional<skui::ScrollState> pendingBottomScrollState =
        batchedBottomScrollRuntime.scrollStateById("vertical");
    ok = expect(pendingBottomScrollState &&
                    pendingBottomScrollState->scrollY == 0.0f &&
                    pendingBottomScrollState->maxScrollY == 60.0f,
                "batched bottom scrolling should wait for pending layout") &&
         ok;
    batchedBottomScrollRuntime.endUpdate();
    const std::optional<skui::ScrollState> committedBottomScrollState =
        batchedBottomScrollRuntime.scrollStateById("vertical");
    ok = expect(committedBottomScrollState &&
                    committedBottomScrollState->scrollY == 160.0f &&
                    committedBottomScrollState->maxScrollY == 160.0f,
                "batched bottom scrolling should use the committed layout range") &&
         ok;
    ok = expect(batchedBottomScrollEvents == std::vector<float>{160.0f},
                "batched bottom scrolling should emit the committed offset") &&
         ok;

    constexpr std::string_view nestedScrollHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root { position:relative; width:140px; height:120px; background-color:#000000; }
    .outer { position:absolute; left:10px; top:10px; width:80px; height:60px; overflow:auto; }
    .inner { position:absolute; left:0px; top:80px; width:60px; height:40px; overflow:auto; }
    .target { position:absolute; left:0px; top:70px; width:20px; height:20px; }
  </style>
</head>
<body>
  <div class="root">
    <div id="outer" class="outer" data-action="outer-scroll">
      <div id="inner" class="inner" data-action="inner-scroll">
        <div id="nested-target" class="target"></div>
      </div>
    </div>
  </div>
</body>
</html>
)html";
    std::vector<std::string> nestedScrollEventIds;
    skui::RuntimeOptions nestedScrollOptions = options;
    nestedScrollOptions.onElementEvent = [&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Scroll) {
            nestedScrollEventIds.push_back(event.id);
        }
    };
    skui::Runtime nestedScrollRuntime(nestedScrollOptions);
    nestedScrollRuntime.resize(kWidth, 120, 1.0f);
    if (!nestedScrollRuntime.loadDocumentFromString(nestedScrollHtml, "")) {
        std::cerr << "nested programmatic scroll load failed: "
                  << nestedScrollRuntime.lastError() << "\n";
        return 1;
    }
    ok = expect(nestedScrollRuntime.scrollIntoViewById("nested-target"),
                "scrollIntoViewById should handle nested scroll containers") && ok;
    const std::optional<skui::ScrollState> innerScrollState =
        nestedScrollRuntime.scrollStateById("inner");
    const std::optional<skui::ScrollState> outerScrollState =
        nestedScrollRuntime.scrollStateById("outer");
    ok = expect(innerScrollState && innerScrollState->scrollY == 50.0f &&
                    outerScrollState && outerScrollState->scrollY == 60.0f,
                "scrollIntoViewById should adjust every scrollable ancestor") && ok;
    ok = expect(nestedScrollEventIds == std::vector<std::string>{"inner", "outer"},
                "nested scroll events should follow inner-to-outer order") && ok;

    std::vector<float> continuousScrollOffsets;
    skui::RuntimeOptions continuousScrollOptions = options;
    continuousScrollOptions.onElementEvent = [&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Scroll) {
            continuousScrollOffsets.push_back(event.scrollY);
        }
    };
    skui::Runtime continuousScrollRuntime(continuousScrollOptions);
    continuousScrollRuntime.resize(kWidth, kHeight, 1.0f);
    if (!continuousScrollRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "continuous scroll load failed: "
                  << continuousScrollRuntime.lastError() << "\n";
        return 1;
    }
    sendWheel(continuousScrollRuntime, 20.0f, 20.0f, -30.0f);
    sendWheel(continuousScrollRuntime, 20.0f, 20.0f, -30.0f);
    sendWheel(continuousScrollRuntime, 20.0f, 20.0f, -30.0f);
    ok = expect(continuousScrollOffsets.size() == 3,
                "continuous wheel input should emit each accepted scroll event") &&
         ok;
    if (continuousScrollOffsets.size() == 3) {
        ok = expect(
                 std::abs(continuousScrollOffsets[0] - 12.0f) <= 0.001f &&
                     std::abs(continuousScrollOffsets[1] - 24.0f) <= 0.001f &&
                     std::abs(continuousScrollOffsets[2] - 36.0f) <= 0.001f,
                 "each wheel input should immediately add its mapped offset") &&
             ok;
    }
    ok = renderAfterScroll(continuousScrollRuntime) && ok;
    uint32_t continuousScrollSettled = 0;
    ok = renderPixel(continuousScrollRuntime, 20, 35, continuousScrollSettled) && ok;
    ok = expect(continuousScrollSettled == solidColor(0xAB, 0xCD, 0xEF),
                "continuous wheel targets should accumulate to the final offset") &&
         ok;

    std::vector<float> directReverseOffsets;
    skui::RuntimeOptions directReverseOptions = options;
    directReverseOptions.onElementEvent = [&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Scroll) {
            directReverseOffsets.push_back(event.scrollY);
        }
    };
    skui::Runtime directReverseRuntime(directReverseOptions);
    directReverseRuntime.resize(kWidth, kHeight, 1.0f);
    if (!directReverseRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "direct reverse scroll load failed: "
                  << directReverseRuntime.lastError() << "\n";
        return 1;
    }
    sendWheel(directReverseRuntime, 20.0f, 20.0f, -120.0f);
    sendWheel(directReverseRuntime, 20.0f, 20.0f, -120.0f);
    sendWheel(directReverseRuntime, 20.0f, 20.0f, 120.0f);
    ok = expect(directReverseOffsets.size() == 3,
                "direct reverse scroll should emit each accepted wheel event") &&
         ok;
    if (directReverseOffsets.size() == 3) {
        ok = expect(
                 std::abs(directReverseOffsets[0] - 48.0f) <= 0.001f &&
                     std::abs(directReverseOffsets[1] - 60.0f) <= 0.001f &&
                     std::abs(directReverseOffsets[2] - 12.0f) <= 0.001f,
                 "reverse wheel input should immediately subtract its mapped "
                 "offset after boundary clamping") &&
             ok;
    }

    constexpr std::string_view dynamicListScrollHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .viewport {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 60px;
      height: 40px;
      overflow-y: auto;
      overflow-x: hidden;
      background-color: #111111;
    }
    .message-list {
      position: absolute;
      left: 0px;
      top: 0px;
      right: 0px;
      flex-direction: column;
    }
    .message {
      position: relative;
      height: 30px;
      flex-shrink: 0;
    }
    .first {
      background-color: #aa0000;
    }
    .second {
      background-color: #0000aa;
    }
    .third {
      background-color: #00aa00;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="viewport">
      <div id="message-list" class="message-list">
        <div class="message first"></div>
        <div id="second" class="message second"></div>
      </div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime dynamicListScrollRuntime(options);
    dynamicListScrollRuntime.resize(kWidth, kHeight, 1.0f);
    if (!dynamicListScrollRuntime.loadDocumentFromString(dynamicListScrollHtml, "")) {
        std::cerr << "dynamic list scroll load failed: "
                  << dynamicListScrollRuntime.lastError() << "\n";
        return 1;
    }

    uint32_t dynamicListInitial = 0;
    uint32_t dynamicListScrolled = 0;
    uint32_t dynamicListAppended = 0;
    uint32_t dynamicListHidden = 0;
    uint32_t dynamicListRemoved = 0;
    ok = renderPixel(dynamicListScrollRuntime, 20, 20, dynamicListInitial) && ok;
    sendWheel(dynamicListScrollRuntime, 20.0f, 20.0f, -240.0f);
    ok = renderAfterScroll(dynamicListScrollRuntime) && ok;
    ok = renderPixel(dynamicListScrollRuntime, 20, 20, dynamicListScrolled) && ok;
    ok = expect(
             dynamicListScrollRuntime.appendHtmlById(
                 "message-list",
                 R"html(<div id="third" class="message third"></div>)html"),
             "appendHtmlById should grow an absolutely positioned scroll list") &&
         ok;
    sendWheel(dynamicListScrollRuntime, 20.0f, 20.0f, -240.0f);
    ok = renderAfterScroll(dynamicListScrollRuntime) && ok;
    ok = renderPixel(dynamicListScrollRuntime, 20, 20, dynamicListAppended) && ok;
    ok = expect(dynamicListScrollRuntime.setVisibleById("second", false),
                "setVisibleById should shrink an absolutely positioned scroll list") &&
         ok;
    ok = renderPixel(dynamicListScrollRuntime, 20, 20, dynamicListHidden) && ok;
    ok = expect(dynamicListScrollRuntime.removeElementById("third"),
                "removeElementById should shrink an absolutely positioned scroll list") &&
         ok;
    ok = renderPixel(dynamicListScrollRuntime, 20, 20, dynamicListRemoved) && ok;
    ok = expect(dynamicListInitial == solidColor(0xAA, 0x00, 0x00),
                "dynamic scroll list should initially show the first item") &&
         ok;
    ok = expect(dynamicListScrolled == solidColor(0x00, 0x00, 0xAA),
                "dynamic scroll list should scroll to the second item") &&
         ok;
    ok = expect(dynamicListAppended == solidColor(0x00, 0xAA, 0x00),
                "appending an item should grow the dynamic scroll range") &&
         ok;
    ok = expect(dynamicListHidden == solidColor(0x00, 0xAA, 0x00),
                "display none should shrink and clamp the dynamic scroll range") &&
         ok;
    ok = expect(dynamicListRemoved == solidColor(0xAA, 0x00, 0x00),
                "removing the last item should reset the dynamic scroll range") &&
         ok;

    skui::Runtime scrollbarDragRuntime(options);
    scrollbarDragRuntime.resize(kWidth, kHeight, 1.0f);
    if (!scrollbarDragRuntime.loadDocumentFromString(scrollHtml, "")) {
        std::cerr << "scrollbar drag load failed: " << scrollbarDragRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(scrollbarDragRuntime, skui::EventType::MouseDown, 55.0f, 20.0f);
    sendMouse(scrollbarDragRuntime, skui::EventType::MouseMove, 55.0f, 30.0f);
    sendMouse(scrollbarDragRuntime, skui::EventType::MouseUp, 55.0f, 30.0f);
    sendMouse(scrollbarDragRuntime, skui::EventType::MouseMove, 55.0f, 14.0f);
    uint32_t scrollbarAfterRelease = 0;
    ok = renderPixel(scrollbarDragRuntime, 20, 20, scrollbarAfterRelease) && ok;
    ok = expect(scrollbarAfterRelease == solidColor(0xAB, 0xCD, 0xEF),
                "scrollbar thumb should stop following the pointer after mouse up") && ok;

    constexpr std::string_view stableScrollbarHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .stable {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 50px;
      height: 40px;
      overflow-y: auto;
      overflow-x: hidden;
      scrollbar-gutter: stable;
      background-color: #111111;
    }
    .fill {
      position: absolute;
      left: 0px;
      top: 0px;
      width: 50px;
      height: 80px;
      background-color: #abcdef;
    }
  </style>
</head>
<body>
  <div class="root">
    <div class="stable">
      <div class="fill"></div>
    </div>
  </div>
</body>
</html>
)html";

    skui::Runtime stableScrollbarRuntime(options);
    stableScrollbarRuntime.resize(kWidth, kHeight, 1.0f);
    if (!stableScrollbarRuntime.loadDocumentFromString(stableScrollbarHtml, "")) {
        std::cerr << "stable scrollbar load failed: " << stableScrollbarRuntime.lastError() << "\n";
        return 1;
    }
    uint32_t stableContent = 0;
    uint32_t stableGutter = 0;
    uint32_t stableThumb = 0;
    ok = renderPixel(stableScrollbarRuntime, 20, 20, stableContent) && ok;
    ok = renderPixel(stableScrollbarRuntime, 52, 45, stableGutter) && ok;
    ok = renderPixel(stableScrollbarRuntime, 55, 25, stableThumb) && ok;
    ok = expect(stableContent == solidColor(0xAB, 0xCD, 0xEF), "stable scrollbar container should still render visible child content") && ok;
    ok = expect(stableGutter == solidColor(0x1D, 0x24, 0x2B), "scrollbar-gutter stable should reserve space outside child content") && ok;
    ok = expect(stableThumb == solidColor(0x44, 0xDC, 0xD2), "scrollbar-gutter stable should still render a vertical thumb") && ok;

    constexpr std::string_view textareaHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      position: relative;
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .notes {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 64px;
      background-color: #112233;
      color: #ffffff;
      font-size: 14px;
    }
    .notes:focus {
      background-color: #334455;
    }
  </style>
</head>
<body>
  <div class="root">
    <textarea id="notes" class="notes" placeholder="notes"></textarea>
  </div>
</body>
</html>
)html";

    std::string textareaClipboard;
    skui::RuntimeOptions textareaOptions = options;
    textareaOptions.readClipboardText = [&] { return textareaClipboard; };
    textareaOptions.writeClipboardText = [&](std::string_view text) { textareaClipboard = std::string(text); };
    skui::Runtime textareaRuntime(textareaOptions);
    textareaRuntime.resize(kWidth, kHeight, 1.0f);

    std::string textareaValue;
    textareaRuntime.setElementEventCallback([&](const skui::ElementEvent& event) {
        if (event.type == skui::ElementEventType::Input) {
            textareaValue = event.value;
        }
    });

    if (!textareaRuntime.loadDocumentFromString(textareaHtml, "")) {
        std::cerr << "textarea load failed: " << textareaRuntime.lastError() << "\n";
        return 1;
    }

    sendMouse(textareaRuntime, skui::EventType::MouseDown, 20.0f, 20.0f);
    sendMouse(textareaRuntime, skui::EventType::MouseUp, 20.0f, 20.0f);
    sendText(textareaRuntime, "one");
    sendKey(textareaRuntime, 0x0D);
    sendText(textareaRuntime, "two");
    ok = expect(textareaValue == "one\ntwo", "textarea should accept Enter and preserve line breaks") && ok;
    sendKey(textareaRuntime, 'A', false, true);
    sendKey(textareaRuntime, 'C', false, true);
    ok = expect(textareaClipboard == "one\ntwo", "Ctrl+C should copy multiline textarea selection") && ok;
    uint32_t textareaSelectionTop = 0;
    uint32_t textareaSelectionBoundary = 0;
    uint32_t textareaSelectionBottom = 0;
    ok = renderPixel(textareaRuntime, 20, 15, textareaSelectionTop) && ok;
    ok = renderPixel(textareaRuntime, 20, 29, textareaSelectionBoundary) && ok;
    ok = renderPixel(textareaRuntime, 20, 30, textareaSelectionBottom) && ok;
    ok = expect(textareaSelectionTop == textareaSelectionBoundary &&
                    textareaSelectionBoundary == textareaSelectionBottom,
                "textarea multiline selection should not draw darker seams between selected lines") &&
         ok;
    textareaClipboard = "red\r\nblue";
    sendKey(textareaRuntime, 'V', false, true);
    ok = expect(textareaValue == "red\nblue", "Ctrl+V should normalize CRLF text for textarea") && ok;
    sendKey(textareaRuntime, 'Z', false, true);
    ok = expect(textareaValue == "one\ntwo", "Ctrl+Z should undo textarea edits") && ok;
    sendMouse(textareaRuntime, skui::EventType::MouseDown, 80.0f, 36.0f);
    sendMouse(textareaRuntime, skui::EventType::MouseUp, 80.0f, 36.0f);
    sendKey(textareaRuntime, 0x24);
    sendText(textareaRuntime, "2-");
    ok = expect(textareaValue == "one\n2-two", "textarea Home should move to the current line start") && ok;

    constexpr std::string_view contentEditableHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    .root {
      width: 140px;
      height: 90px;
      background-color: #000000;
    }
    .editor {
      width: 120px;
      min-height: 70px;
      display: flex;
      flex-direction: column;
      background-color: #112233;
      color: #ffffff;
      font-size: 14px;
    }
    .editor:focus {
      background-color: #334455;
    }
    .editor p {
      width: auto;
      min-height: 20px;
      margin: 0;
    }
    .file-node {
      width: 40px;
      height: 24px;
      background-color: #225544;
    }
  </style>
</head>
<body>
  <div class="root">
    <div id="editor" class="editor" contenteditable="true" contenteditable-flow="inline">
      <p id="paragraph-a">hello</p>
    </div>
    <div id="plaintext-host" contenteditable="plaintext-only" style="display:none">
      <p id="plaintext-paragraph">plain</p>
    </div>
  </div>
</body>
</html>
)html";

    std::string contentEditableEventId;
    std::string contentEditableEventValue;
    std::string contentEditableClipboard;
    skui::RuntimeOptions contentEditableOptions = options;
    contentEditableOptions.writeClipboardText =
        [&](std::string_view text) {
            contentEditableClipboard = std::string(text);
        };
    skui::Runtime contentEditableRuntime(contentEditableOptions);
    contentEditableRuntime.resize(kWidth, kHeight, 1.0f);
    contentEditableRuntime.setElementEventCallback(
        [&](const skui::ElementEvent& event) {
            if (event.type == skui::ElementEventType::Input) {
                contentEditableEventId = event.id;
                contentEditableEventValue = event.value;
            }
        });
    if (!contentEditableRuntime.loadDocumentFromString(
            contentEditableHtml,
            "")) {
        std::cerr << "contenteditable load failed: "
                  << contentEditableRuntime.lastError() << "\n";
        return 1;
    }

    ok = expect(contentEditableRuntime.collapseSelection("paragraph-a", 5),
                "contenteditable should collapse the selection in a paragraph") &&
         ok;
    skui::Selection contentEditableSelection =
        contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.rangeCount == 1 &&
                    contentEditableSelection.focusNodeId == "paragraph-a" &&
                    contentEditableSelection.focusOffset == 5 &&
                    contentEditableSelection.range &&
                    contentEditableSelection.range->collapsed,
                "contenteditable should expose browser-shaped Selection and Range state") &&
         ok;
    sendText(contentEditableRuntime, "!");
    ok = expect(contentEditableRuntime.textContentById("paragraph-a") ==
                    std::optional<std::string>("hello!"),
                "contenteditable paragraphs should accept text input") &&
         ok;
    ok = expect(contentEditableEventId == "editor" &&
                    contentEditableEventValue == "hello!",
                "contenteditable input events should target the editing host") &&
         ok;

    ok = expect(contentEditableRuntime.collapseSelection("paragraph-a", 3),
                "contenteditable should move the caret before inserting a node") &&
         ok;
    ok = expect(
             contentEditableRuntime.insertHtmlAtSelection(
                 "editor",
                 R"html(<div id="file-a" class="file-node" contenteditable="false" data-node-type="attachment">report.pdf</div>)html"),
             "contenteditable should insert ordinary HTML at the current selection") &&
         ok;
    std::vector<std::string> contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableChildren.size() == 3 &&
                    contentEditableChildren[0] == "paragraph-a" &&
                    contentEditableChildren[1] == "file-a" &&
                    contentEditableChildren[2] ==
                        contentEditableSelection.focusNodeId,
                "inserted non-editable nodes should remain in normal document order") &&
         ok;
    ok = expect(contentEditableRuntime.textContentById("paragraph-a") ==
                    std::optional<std::string>("hel") &&
                    contentEditableRuntime.textContentById(
                        contentEditableSelection.focusNodeId) ==
                        std::optional<std::string>("lo!"),
                "inserting a block at a text selection should split the paragraph") &&
         ok;
    uint32_t inlineAttachmentPixel = 0;
    ok = renderPixel(
             contentEditableRuntime, 50, 4, inlineAttachmentPixel) &&
         expect(inlineAttachmentPixel == solidColor(0x22, 0x55, 0x44),
                "inline contenteditable flow should keep text and atomic "
                "nodes on the same line") &&
         ok;
    sendMouse(
        contentEditableRuntime, skui::EventType::MouseDown, 112.0f, 4.0f);
    sendMouse(
        contentEditableRuntime, skui::EventType::MouseUp, 112.0f, 4.0f);
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.focusNodeId ==
                    contentEditableChildren[2] &&
                    contentEditableSelection.focusOffset == 3,
                "clicking inline flow whitespace should choose the nearest "
                "text fragment") &&
         ok;
    ok = expect(contentEditableRuntime.collapseSelection(
                    contentEditableChildren[2], 0),
                "contenteditable should restore the caret after inline hit testing") &&
         ok;
    ok = expect(!contentEditableRuntime.collapseSelection("file-a", 0),
                "contenteditable=false nodes should not accept a text selection") &&
         ok;
    ok = expect(!contentEditableRuntime.insertHtmlAtSelection(
                    "paragraph-a", "<div></div>"),
                "HTML insertion should reject a non-host target") &&
         ok;

    ok = expect(contentEditableRuntime.removeElementById("file-a"),
                "removing an inline attachment should update the document") &&
         ok;
    contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableChildren.size() == 1 &&
                    contentEditableChildren.front() == "paragraph-a" &&
                    contentEditableRuntime.textContentById("paragraph-a") ==
                        std::optional<std::string>("hello!") &&
                    contentEditableSelection.focusNodeId == "paragraph-a" &&
                    contentEditableSelection.focusOffset == 3,
                "removing an inline attachment should merge its split text fragments") &&
         ok;

    const std::string secondParagraphId =
        contentEditableRuntime.selection().focusNodeId;
    ok = expect(contentEditableRuntime.collapseSelection(secondParagraphId, 5),
                "contenteditable should place the caret inside the split paragraph") &&
         ok;
    sendKey(contentEditableRuntime, 0x0D);
    contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    const std::string thirdParagraphId =
        contentEditableRuntime.selection().focusNodeId;
    ok = expect(contentEditableChildren.size() == 2 &&
                    contentEditableRuntime.textContentById(secondParagraphId) ==
                        std::optional<std::string>("hello") &&
                    contentEditableRuntime.textContentById(thirdParagraphId) ==
                        std::optional<std::string>("!"),
                "Enter in contenteditable should create an adjacent ordinary paragraph") &&
         ok;
    sendIme(contentEditableRuntime,
            skui::EventType::ImeComposition,
            "composition");
    sendIme(contentEditableRuntime, skui::EventType::ImeEnd);
    sendText(contentEditableRuntime, "done");
    ok = expect(contentEditableRuntime.textContentById(thirdParagraphId) ==
                    std::optional<std::string>("done!"),
                "contenteditable paragraphs should share the existing IME input pipeline") &&
         ok;
    ok = expect(contentEditableRuntime.appendHtmlById(
                    "editor",
                    R"html(<p id="vertical-a">abcdef</p><p id="vertical-b">xy</p>)html"),
                "contenteditable should append paragraphs for vertical navigation") &&
         ok;
    ok = expect(contentEditableRuntime.collapseSelection("vertical-b", 2),
                "contenteditable should place the caret before vertical navigation") &&
         ok;
    sendKey(contentEditableRuntime, 0x26);
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.focusNodeId == "vertical-a" &&
                    contentEditableSelection.focusOffset == 2,
                "Up should move the contenteditable caret to the previous visual line") &&
         ok;
    sendKey(contentEditableRuntime, 0x28);
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.focusNodeId == "vertical-b" &&
                    contentEditableSelection.focusOffset == 2,
                "Down should move the contenteditable caret to the next visual line") &&
         ok;
    uint32_t crossSelectionAnchorBefore = 0;
    uint32_t crossSelectionFocusBefore = 0;
    ok = renderPixel(contentEditableRuntime,
                     10,
                     45,
                     crossSelectionAnchorBefore) &&
         ok;
    ok = renderPixel(contentEditableRuntime,
                     5,
                     65,
                     crossSelectionFocusBefore) &&
         ok;
    sendMouse(contentEditableRuntime,
              skui::EventType::MouseDown,
              2.0f,
              45.0f);
    sendMouse(contentEditableRuntime,
              skui::EventType::MouseMove,
              110.0f,
              65.0f);
    sendMouse(contentEditableRuntime,
              skui::EventType::MouseUp,
              110.0f,
              65.0f);
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.anchorNodeId == "vertical-a" &&
                    contentEditableSelection.anchorOffset == 0 &&
                    contentEditableSelection.focusNodeId == "vertical-b" &&
                    contentEditableSelection.focusOffset == 2,
                "mouse dragging should select across contenteditable paragraphs") &&
         ok;
    uint32_t crossSelectionAnchorAfter = 0;
    uint32_t crossSelectionFocusAfter = 0;
    ok = renderPixel(contentEditableRuntime,
                     10,
                     45,
                     crossSelectionAnchorAfter) &&
         ok;
    ok = renderPixel(contentEditableRuntime,
                     5,
                     65,
                     crossSelectionFocusAfter) &&
         ok;
    ok = expect(crossSelectionAnchorAfter != crossSelectionAnchorBefore &&
                    crossSelectionFocusAfter != crossSelectionFocusBefore,
                "cross-node selection should highlight every selected paragraph") &&
         ok;
    contentEditableClipboard.clear();
    sendKey(contentEditableRuntime, 'C', false, true);
    ok = expect(contentEditableClipboard == "abcdef\nxy",
                "Ctrl+C should preserve paragraph boundaries in a cross-node selection") &&
         ok;

    ok = expect(contentEditableRuntime.setSelectionBaseAndExtent(
                    "paragraph-a", 1, thirdParagraphId, 2),
                "contenteditable should expose a cross-container selection") &&
         ok;
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableSelection.anchorNodeId == "paragraph-a" &&
                    contentEditableSelection.anchorOffset == 1 &&
                    contentEditableSelection.focusNodeId == thirdParagraphId &&
                    contentEditableSelection.focusOffset == 2 &&
                    contentEditableSelection.range &&
                    contentEditableSelection.range->startContainerId ==
                        "paragraph-a" &&
                    contentEditableSelection.range->startOffset == 1 &&
                    contentEditableSelection.range->endContainerId ==
                        thirdParagraphId &&
                    contentEditableSelection.range->endOffset == 2,
                "cross-container Selection should retain both endpoints") &&
         ok;
    sendText(contentEditableRuntime, "X");
    contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    ok = expect(contentEditableRuntime.textContentById("paragraph-a") ==
                    std::optional<std::string>("hXne!") &&
                    std::find(contentEditableChildren.begin(),
                              contentEditableChildren.end(),
                              thirdParagraphId) ==
                        contentEditableChildren.end(),
                "text input should replace a cross-container selection") &&
         ok;
    ok = expect(contentEditableRuntime.setSelectionBaseAndExtent(
                    "paragraph-a", 1, "vertical-a", 2),
                "contenteditable should select text before inserting HTML") &&
         ok;
    ok = expect(contentEditableRuntime.insertHtmlAtSelection(
                    "editor",
                    R"html(<div id="file-cross" contenteditable="false">cross.zip</div>)html"),
                "HTML insertion should replace a cross-container selection") &&
         ok;
    contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    contentEditableSelection = contentEditableRuntime.selection();
    ok = expect(contentEditableChildren.size() == 4 &&
                    contentEditableChildren[0] == "paragraph-a" &&
                    contentEditableChildren[1] == "file-cross" &&
                    contentEditableRuntime.textContentById("paragraph-a") ==
                        std::optional<std::string>("h") &&
                    contentEditableRuntime.textContentById(
                        contentEditableSelection.focusNodeId) ==
                        std::optional<std::string>("cdef"),
                "cross-container HTML insertion should preserve only the unselected text") &&
         ok;

    ok = expect(contentEditableRuntime.collapseSelection(
                    "paragraph-a", 3),
                "contenteditable should restore the caret before Delete testing") &&
         ok;
    ok = expect(contentEditableRuntime.insertHtmlAtSelection(
                    "editor",
                    R"html(<div id="file-b" contenteditable="false">archive.zip</div>)html"),
                "contenteditable should insert a second atomic node") &&
         ok;
    ok = expect(contentEditableRuntime.collapseSelection(
                    "paragraph-a", 3),
                "contenteditable should place the caret before an atomic node") &&
         ok;
    sendKey(contentEditableRuntime, 0x2E);
    contentEditableChildren =
        contentEditableRuntime.childElementIdsById("editor");
    ok = expect(std::find(contentEditableChildren.begin(),
                          contentEditableChildren.end(),
                          "file-b") == contentEditableChildren.end(),
                "Delete beside contenteditable=false should delete the atomic node") &&
         ok;
    ok = expect(contentEditableRuntime.collapseSelection(
                    "plaintext-paragraph", 5),
                "contenteditable=plaintext-only should create an editing host") &&
         ok;
    sendText(contentEditableRuntime, " text");
    ok = expect(contentEditableRuntime.textContentById(
                    "plaintext-paragraph") ==
                    std::optional<std::string>("plain text") &&
                    contentEditableEventId == "plaintext-host",
                "plaintext-only descendants should inherit editing and target their host") &&
         ok;

    constexpr std::string_view wrappedEditableUrl =
        "https://www.bilibili.com/video/BV1Pm4y127ui/?share_source="
        "copy_web&vd_source=eab9a93ad11792ced9853cdf23c6d5f5";
    const std::string wrappedEditableHtml =
        R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width: 140px; height: 90px; margin: 0; background-color: #000000; }
    #wrapped-editor {
      width: 120px;
      min-height: 70px;
      display: flex;
      flex-direction: column;
      color: #ffffff;
      font-size: 14px;
    }
    #wrapped-url { width: 96px; min-height: 20px; margin: 0; }
  </style>
</head>
<body>
  <div id="wrapped-editor" contenteditable="true" contenteditable-flow="inline">
    <p id="wrapped-url">)html" +
        std::string(wrappedEditableUrl) +
        R"html(</p>
  </div>
</body>
</html>
)html";
    skui::Runtime wrappedEditableRuntime(options);
    wrappedEditableRuntime.resize(kWidth, kHeight, 1.0f);
    ok = expect(wrappedEditableRuntime.loadDocumentFromString(
                    wrappedEditableHtml),
                "wrapped contenteditable document should load") &&
         ok;
    const std::string wrappedLinkRange =
        "0:" + std::to_string(wrappedEditableUrl.size()) +
        ":open-url:" + std::string(wrappedEditableUrl);
    ok = expect(wrappedEditableRuntime.setAttributeById(
                    "wrapped-url", "data-links", wrappedLinkRange),
                "contenteditable URL should accept link range metadata") &&
         ok;
    ok = expect(wrappedEditableRuntime.collapseSelection("wrapped-url", 0),
                "wrapped contenteditable should place the caret at the URL start") &&
         ok;
    const std::optional<skui::LayoutRect> wrappedUrlStartCaret =
        wrappedEditableRuntime.editingCaretRect();
    ok = expect(wrappedEditableRuntime.collapseSelection(
                    "wrapped-url", wrappedEditableUrl.size()),
                "wrapped contenteditable should place the caret at the URL end") &&
         ok;
    const std::optional<skui::LayoutRect> wrappedUrlEndCaret =
        wrappedEditableRuntime.editingCaretRect();
    ok = expect(wrappedUrlStartCaret.has_value() &&
                    wrappedUrlEndCaret.has_value() &&
                    wrappedUrlEndCaret->y > wrappedUrlStartCaret->y + 10.0f,
                "long contenteditable URLs should wrap onto multiple visual lines") &&
         ok;
    std::vector<uint32_t> wrappedEditablePixels;
    ok = renderPixels(wrappedEditableRuntime, wrappedEditablePixels) && ok;
    ok = expect(std::count(wrappedEditablePixels.begin(),
                           wrappedEditablePixels.end(),
                           solidColor(11, 105, 183)) > 0,
                "contenteditable URL ranges should render with link styling") &&
         ok;

    constexpr std::string_view atomicSelectionHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width: 220px; height: 140px; margin: 0; background-color: #000000; }
    .selection-host { position: absolute; display: flex; flex-direction: row; left: 0; width: 180px; height: 30px; }
    #editable-selection-host { top: 0; }
    #readonly-selection-host { top: 50px; }
    #atomic-only-selection-host { top: 100px; }
    .selection-text { width: 40px; height: 24px; color: #ffffff; }
    .selection-atomic { width: 40px; height: 24px; background-color: #225544; }
  </style>
</head>
<body>
  <div id="editable-selection-host" class="selection-host" contenteditable="true">
    <p id="editable-selection-before" class="selection-text">before</p>
    <div id="editable-selection-atomic" class="selection-atomic" contenteditable="false"></div>
    <p id="editable-selection-after" class="selection-text">after</p>
  </div>
  <div id="readonly-selection-host" class="selection-host" contenteditable="true" aria-readonly="true">
    <p id="readonly-selection-before" class="selection-text">before</p>
    <div id="readonly-selection-atomic" class="selection-atomic" contenteditable="false"></div>
    <p id="readonly-selection-after" class="selection-text">after</p>
  </div>
  <div id="atomic-only-selection-host" class="selection-host" contenteditable="true" aria-readonly="true">
    <div id="atomic-only-selection-target" class="selection-atomic" contenteditable="false"></div>
  </div>
</body>
</html>
)html";
    skui::Runtime atomicSelectionRuntime(options);
    atomicSelectionRuntime.resize(220, 140, 1.0f);
    ok = expect(atomicSelectionRuntime.loadDocumentFromString(
                    atomicSelectionHtml),
                "atomic selection document should load") &&
         ok;
    uint32_t editableAtomicBefore = 0;
    uint32_t readonlyAtomicBefore = 0;
    ok = renderPixel(atomicSelectionRuntime,
                     60,
                     12,
                     editableAtomicBefore) &&
         renderPixel(atomicSelectionRuntime,
                     60,
                     62,
                     readonlyAtomicBefore) &&
         ok;
    ok = expect(atomicSelectionRuntime.setSelectionBaseAndExtent(
                    "editable-selection-before",
                    0,
                    "editable-selection-after",
                    5),
                "contenteditable should select across an atomic attachment") &&
         ok;
    uint32_t editableAtomicAfter = 0;
    ok = renderPixel(atomicSelectionRuntime,
                     60,
                     12,
                     editableAtomicAfter) &&
         expect(editableAtomicAfter != editableAtomicBefore,
                "cross-node selection should highlight atomic attachments") &&
         ok;
    ok = expect(atomicSelectionRuntime.setSelectionBaseAndExtent(
                    "readonly-selection-before",
                    0,
                    "readonly-selection-after",
                    5),
                "read-only contenteditable should expose document selection") &&
         ok;
    uint32_t readonlyAtomicAfter = 0;
    ok = renderPixel(atomicSelectionRuntime,
                     60,
                     62,
                     readonlyAtomicAfter) &&
         expect(readonlyAtomicAfter != readonlyAtomicBefore,
                "read-only document selection should highlight atomic content") &&
         ok;
    sendText(atomicSelectionRuntime, "X");
    ok = expect(atomicSelectionRuntime.textContentById(
                    "readonly-selection-before") ==
                    std::optional<std::string>("before") &&
                    atomicSelectionRuntime.textContentById(
                        "readonly-selection-after") ==
                    std::optional<std::string>("after"),
                "aria-readonly contenteditable should reject text mutation") &&
         ok;
    ok = expect(atomicSelectionRuntime.collapseSelection(
                    "editable-selection-before", 0),
                "atomic selection test should reset the editable caret") &&
         ok;
    uint32_t editableAtomicBeforeDrag = 0;
    ok = renderPixel(atomicSelectionRuntime,
                     60,
                     12,
                     editableAtomicBeforeDrag) &&
         ok;
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseDown,
              2.0f,
              12.0f);
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseMove,
              118.0f,
              12.0f);
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseUp,
              118.0f,
              12.0f);
    uint32_t editableAtomicAfterDrag = 0;
    ok = renderPixel(atomicSelectionRuntime,
                     60,
                     12,
                     editableAtomicAfterDrag) &&
         expect(editableAtomicAfterDrag != editableAtomicBeforeDrag,
                "mouse dragging should include an atomic attachment") &&
         ok;
    uint32_t atomicOnlyBeforeDrag = 0;
    ok = renderPixelAt(atomicSelectionRuntime,
                       220,
                       140,
                       20,
                       112,
                       atomicOnlyBeforeDrag) &&
         ok;
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseDown,
              4.0f,
              112.0f);
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseMove,
              36.0f,
              112.0f);
    sendMouse(atomicSelectionRuntime,
              skui::EventType::MouseUp,
              36.0f,
              112.0f);
    uint32_t atomicOnlyAfterDrag = 0;
    ok = renderPixelAt(atomicSelectionRuntime,
                       220,
                       140,
                       20,
                       112,
                       atomicOnlyAfterDrag) &&
         expect(atomicOnlyAfterDrag != atomicOnlyBeforeDrag,
                "an atomic-only read-only document should support dragging selection") &&
         ok;

    ok = testReadOnlyMultilineDrag(options) && ok;
    ok = testRichClipboard(options) && ok;

    constexpr std::string_view cssRenderingParityHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body {
      width: 100%;
      height: 100%;
      margin: 0;
      background: #000000;
    }
    .close-icon {
      position: absolute;
      left: 10px;
      top: 10px;
    }
    .edge-borders {
      position: absolute;
      box-sizing: border-box;
      left: 50px;
      top: 10px;
      width: 60px;
      height: 40px;
      background: #112233;
      border-top: 1px solid #ff0000;
      border-bottom: 2px solid #00ff00;
    }
    .masked {
      position: absolute;
      left: 10px;
      top: 55px;
      width: 40px;
      height: 30px;
      background: #ffffff;
      mask-image: linear-gradient(
        180deg,
        rgba(0, 0, 0, 1),
        rgba(0, 0, 0, 0)
      );
    }
    .inset-shadow {
      position: absolute;
      left: 70px;
      top: 55px;
      width: 60px;
      height: 30px;
      background: #ffffff;
      box-shadow: inset 0 0 18px rgba(0, 0, 0, 0.85);
    }
  </style>
</head>
<body>
  <svg class="close-icon" width="28" height="28" viewBox="0 0 24 24" fill="none">
    <path d="M6 6L18 18M18 6L6 18" stroke="#ffffff" stroke-width="2" />
  </svg>
  <div class="edge-borders"></div>
  <div class="masked"></div>
  <div class="inset-shadow"></div>
</body>
</html>
)html";

    skui::Runtime cssRenderingParityRuntime(options);
    cssRenderingParityRuntime.resize(kWidth, kHeight, 1.0f);
    if (!cssRenderingParityRuntime.loadDocumentFromString(
            cssRenderingParityHtml,
            "")) {
        std::cerr << "CSS rendering parity load failed: "
                  << cssRenderingParityRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> cssRenderingParityPixels;
    ok = renderPixels(cssRenderingParityRuntime, cssRenderingParityPixels) && ok;
    ok = expect(
             countBrightPixels(cssRenderingParityPixels, 8, 8, 40, 40) > 20,
             "SVG width and height presentation attributes should size inline icons") &&
         ok;
    ok = expect(pixelAt(cssRenderingParityPixels, 70, 10) ==
                    solidColor(0xFF, 0x00, 0x00),
                "border-top shorthand should draw only the top edge") &&
         ok;
    ok = expect(pixelAt(cssRenderingParityPixels, 70, 49) ==
                    solidColor(0x00, 0xFF, 0x00),
                "border-bottom shorthand should draw the bottom edge") &&
         ok;
    ok = expect(pixelAt(cssRenderingParityPixels, 50, 25) ==
                    solidColor(0x11, 0x22, 0x33),
                "unspecified border edges should remain transparent") &&
         ok;
    const unsigned maskTop =
        (pixelAt(cssRenderingParityPixels, 30, 57) >> 16u) & 0xFFu;
    const unsigned maskBottom =
        (pixelAt(cssRenderingParityPixels, 30, 82) >> 16u) & 0xFFu;
    ok = expect(maskTop > 200u && maskBottom < 60u,
                "mask-image gradients should progressively attenuate element alpha") &&
         ok;
    const unsigned insetEdge =
        (pixelAt(cssRenderingParityPixels, 72, 70) >> 16u) & 0xFFu;
    const unsigned insetCenter =
        (pixelAt(cssRenderingParityPixels, 100, 70) >> 16u) & 0xFFu;
    ok = expect(insetCenter > insetEdge + 60u,
                "inset shadows should blur inward instead of drawing a hard stroke") &&
         ok;

    constexpr std::string_view flexAutoMarginHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width:100%; height:100%; margin:0; background:#000000; }
    .row {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 30px;
      display: flex;
      align-items: center;
      gap: 8px;
    }
    .lead { width:20px; height:20px; background:#ff0000; }
    .close {
      width: 36px;
      height: 30px;
      margin-left: auto;
      display: flex;
      align-items: center;
      justify-content: center;
      color: #ffffff;
      border: 0;
      background: transparent;
    }
  </style>
</head>
<body>
  <div class="row">
    <div class="lead"></div>
    <button class="close">
      <svg width="28" height="28" viewBox="0 0 24 24" fill="none">
        <path d="M6 6l12 12M18 6L6 18" stroke="currentColor" stroke-width="2" />
      </svg>
    </button>
  </div>
</body>
</html>
)html";
    skui::Runtime flexAutoMarginRuntime(options);
    flexAutoMarginRuntime.resize(kWidth, kHeight, 1.0f);
    if (!flexAutoMarginRuntime.loadDocumentFromString(flexAutoMarginHtml, "")) {
        std::cerr << "flex auto margin load failed: "
                  << flexAutoMarginRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> flexAutoMarginPixels;
    ok = renderPixels(flexAutoMarginRuntime, flexAutoMarginPixels) && ok;
    ok = expect(
             countBrightPixels(flexAutoMarginPixels, 100, 8, 132, 42) > 20,
             "flex gap should preserve a child's auto margin") &&
         ok;

    constexpr std::string_view formControlHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body {
      width: 100%;
      height: 100%;
      margin: 0;
      background: #000000;
    }
    button {
      position: absolute;
      left: 10px;
      width: 100px;
      height: 30px;
      padding: 0;
      border: 0;
      background: #202020;
      color: #ffffff;
      font-size: 16px;
    }
    .default-button { top: 2px; }
    .left-button {
      top: 34px;
      text-align: left;
    }
    select {
      position: absolute;
      left: 10px;
      top: 66px;
      width: 120px;
      height: 22px;
      padding: 0 28px 0 6px;
      font-size: 12px;
      line-height: 1;
    }
    .default-choice { display: none; }
  </style>
</head>
<body>
  <button class="default-button">OK</button>
  <button class="left-button">OK</button>
  <select id="choice">
    <option id="fallback-option">Fallback</option>
    <option id="label-option" value="label-value" label="Shown Label">Ignored Text</option>
    <option id="alpha" value="alpha">Alpha</option>
    <option id="beta" value="beta" selected>Beta</option>
    <option id="disabled-option" value="disabled" disabled>Disabled</option>
  </select>
  <select id="default-choice" class="default-choice">
    <option value="disabled" disabled>Disabled</option>
    <option value="enabled">Enabled</option>
    <option value="last">Last</option>
  </select>
</body>
</html>
)html";

    skui::Runtime formControlRuntime(options);
    formControlRuntime.resize(kWidth, kHeight, 1.0f);
    int selectInputEvents = 0;
    int selectChangeEvents = 0;
    int defaultSelectInputEvents = 0;
    std::string selectedValue;
    std::string selectedText;
    std::string defaultSelectedValue;
    formControlRuntime.setElementEventCallback(
        [&](const skui::ElementEvent& event) {
            if (event.id == "default-choice" &&
                event.type == skui::ElementEventType::Input) {
                ++defaultSelectInputEvents;
                defaultSelectedValue = event.value;
                return;
            }
            if (event.id != "choice") {
                return;
            }
            if (event.type == skui::ElementEventType::Input) {
                ++selectInputEvents;
                selectedValue = event.value;
                selectedText = event.text;
            } else if (event.type == skui::ElementEventType::Change) {
                ++selectChangeEvents;
            }
        });
    if (!formControlRuntime.loadDocumentFromString(formControlHtml, "")) {
        std::cerr << "form control load failed: "
                  << formControlRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> formControlPixels;
    ok = renderPixels(formControlRuntime, formControlPixels) && ok;
    ok = expect(
             countBrightPixels(formControlPixels, 45, 7, 78, 28) > 8 &&
                 countBrightPixels(formControlPixels, 10, 7, 38, 28) == 0,
             "button text should use the browser-like centered default") &&
         ok;
    ok = expect(
             countBrightPixels(formControlPixels, 10, 39, 38, 60) > 8,
             "author text-align should override the button default") &&
         ok;

    sendMouse(formControlRuntime, skui::EventType::MouseDown, 20.0f, 76.0f);
    sendMouse(formControlRuntime, skui::EventType::MouseUp, 20.0f, 76.0f);
    ok = renderPixels(formControlRuntime, formControlPixels) && ok;
    ok = expect(
             pixelAt(formControlPixels, 20, 40) != solidColor(0, 0, 0),
             "open select popup should render in the top layer") &&
         ok;
    sendMouse(formControlRuntime, skui::EventType::MouseDown, 20.0f, 18.0f);
    sendMouse(formControlRuntime, skui::EventType::MouseUp, 20.0f, 18.0f);
    ok = expect(selectInputEvents == 1 && selectChangeEvents == 1 &&
                    selectedValue == "alpha" && selectedText == "Alpha",
                "mouse selection should emit standard input and change events") &&
         ok;

    sendKey(formControlRuntime, 0x28);
    ok = expect(selectInputEvents == 2 && selectChangeEvents == 2 &&
                    selectedValue == "beta" && selectedText == "Beta",
                "closed select should change value with the down arrow") &&
         ok;
    sendKey(formControlRuntime, 0x28);
    ok = expect(selectInputEvents == 2 && selectChangeEvents == 2,
                "keyboard navigation should skip disabled options") &&
         ok;
    sendKey(formControlRuntime, 0x20);
    sendKey(formControlRuntime, 0x26);
    sendKey(formControlRuntime, 0x0D);
    ok = expect(selectInputEvents == 3 && selectChangeEvents == 3 &&
                    selectedValue == "alpha",
                "open select should commit its highlighted option with Enter") &&
         ok;
    ok = expect(formControlRuntime.setValueById("choice", "beta"),
                "setValueById should accept a standard select value") &&
         ok;
    sendKey(formControlRuntime, 0x26);
    ok = expect(selectInputEvents == 4 && selectedValue == "alpha",
                "programmatic select values should synchronize keyboard state") &&
         ok;
    ok = expect(formControlRuntime.setValueById("choice", "Fallback"),
                "an option without value should use its text as the value") &&
         ok;
    sendKey(formControlRuntime, 0x28);
    ok = expect(selectInputEvents == 5 && selectChangeEvents == 5 &&
                    selectedValue == "label-value" &&
                    selectedText == "Shown Label",
                "option label should be distinct from its standard value") &&
         ok;
    ok = expect(formControlRuntime.removeAttributeById(
                    "label-option", "selected"),
                "selected should be removable from the current option") &&
         ok;
    sendKey(formControlRuntime, 0x26);
    ok = expect(selectInputEvents == 5 && selectChangeEvents == 5,
                "removing selected should rerun the default selection rule") &&
         ok;
    ok = expect(formControlRuntime.setValueById("choice", "missing"),
                "an unknown select value should clear the selection") &&
         ok;
    sendKey(formControlRuntime, 0x28);
    ok = expect(selectInputEvents == 6 && selectChangeEvents == 6 &&
                    selectedValue == "Fallback",
                "keyboard navigation should recover from no selection") &&
         ok;
    ok = expect(formControlRuntime.setVisibleById("choice", false) &&
                    formControlRuntime.setVisibleById("default-choice", true),
                "select visibility should update for default-state testing") &&
         ok;
    sendMouse(formControlRuntime, skui::EventType::MouseDown, 20.0f, 76.0f);
    sendMouse(formControlRuntime, skui::EventType::MouseUp, 20.0f, 76.0f);
    sendKey(formControlRuntime, 0x1B);
    sendKey(formControlRuntime, 0x28);
    ok = expect(defaultSelectInputEvents == 1 &&
                    defaultSelectedValue == "last",
                "default select state should skip a disabled first option") &&
         ok;

    constexpr std::string_view browserChoiceControlHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width:100%; height:100%; margin:0; background:#000000; }
    input { position:absolute; left:10px; width:18px; height:18px; }
    #notify { top:10px; }
    #notify-label {
      position:absolute;
      left:5px;
      top:5px;
      width:33px;
      height:28px;
    }
    #mode-a { top:37px; }
    #mode-b { top:64px; }
    select {
      position:absolute;
      left:40px;
      top:5px;
      width:95px;
      height:80px;
      padding:4px;
      font-size:14px;
      line-height:1;
    }
  </style>
</head>
<body>
  <input id="notify" type="checkbox" value="mail" checked>
  <label id="notify-label" for="notify"></label>
  <input id="mode-a" type="radio" name="mode" value="a" checked>
  <input id="mode-b" type="radio" name="mode" value="b">
  <select id="layers" multiple size="3">
    <option value="roads" selected>Roads</option>
    <option value="disabled" disabled>Disabled</option>
    <option value="labels" selected>Labels</option>
    <option value="terrain">Terrain</option>
  </select>
</body>
</html>
)html";
    skui::Runtime browserChoiceControlRuntime(options);
    browserChoiceControlRuntime.resize(kWidth, kHeight, 1.0f);
    int checkboxInputEvents = 0;
    int checkboxChangeEvents = 0;
    bool checkboxChecked = true;
    int radioInputEvents = 0;
    std::string checkedRadioValue;
    int multipleInputEvents = 0;
    std::vector<std::string> multipleValues;
    browserChoiceControlRuntime.setElementEventCallback(
        [&](const skui::ElementEvent& event) {
            if (event.id == "notify") {
                if (event.type == skui::ElementEventType::Input) {
                    ++checkboxInputEvents;
                    checkboxChecked = event.checked;
                    ok = expect(event.value == "mail",
                                "checkbox events should expose the standard value") &&
                         ok;
                } else if (event.type == skui::ElementEventType::Change) {
                    ++checkboxChangeEvents;
                }
                return;
            }
            if ((event.id == "mode-a" || event.id == "mode-b") &&
                event.type == skui::ElementEventType::Input) {
                ++radioInputEvents;
                checkedRadioValue = event.value;
                ok = expect(event.checked,
                            "activated radio events should expose checked=true") &&
                     ok;
                return;
            }
            if (event.id == "layers" &&
                event.type == skui::ElementEventType::Input) {
                ++multipleInputEvents;
                multipleValues = event.selectedValues;
            }
        });
    if (!browserChoiceControlRuntime.loadDocumentFromString(
            browserChoiceControlHtml,
            "")) {
        std::cerr << "browser choice control load failed: "
                  << browserChoiceControlRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> browserChoiceControlPixels;
    ok = renderPixels(browserChoiceControlRuntime,
                      browserChoiceControlPixels) &&
         ok;
    const uint32_t checkedCheckboxPixel =
        pixelAt(browserChoiceControlPixels, 14, 14);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              19.0f,
              19.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              19.0f,
              19.0f);
    ok = renderPixels(browserChoiceControlRuntime,
                      browserChoiceControlPixels) &&
         ok;
    ok = expect(checkboxInputEvents == 1 && checkboxChangeEvents == 1 &&
                    !checkboxChecked &&
                    pixelAt(browserChoiceControlPixels, 14, 14) !=
                        checkedCheckboxPixel,
                "checkbox clicks should toggle state, paint, input, and change") &&
         ok;
    sendKey(browserChoiceControlRuntime, 0x20);
    ok = expect(checkboxInputEvents == 2 && checkboxChangeEvents == 2 &&
                    checkboxChecked,
                "Space should toggle the focused checkbox") &&
         ok;
    ok = expect(browserChoiceControlRuntime.removeAttributeById(
                    "notify",
                    "checked") &&
                    browserChoiceControlRuntime.setAttributeById(
                        "notify",
                        "checked",
                        ""),
                "dynamic checked attributes should synchronize checkbox state") &&
         ok;
    ok = expect(checkboxInputEvents == 2 && checkboxChangeEvents == 2,
                "programmatic checked changes should not emit input or change") &&
         ok;
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              34.0f,
              19.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              34.0f,
              19.0f);
    ok = expect(checkboxInputEvents == 3 && checkboxChangeEvents == 3 &&
                    !checkboxChecked,
                "label for should activate its associated checkbox") &&
         ok;
    ok = expect(browserChoiceControlRuntime.setAttributeById(
                    "notify",
                    "disabled",
                    ""),
                "checkbox should accept the standard disabled attribute") &&
         ok;
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              34.0f,
              19.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              34.0f,
              19.0f);
    ok = expect(checkboxInputEvents == 3 && checkboxChangeEvents == 3,
                "disabled checkboxes should ignore label activation") &&
         ok;

    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              19.0f,
              73.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              19.0f,
              73.0f);
    ok = expect(radioInputEvents == 1 && checkedRadioValue == "b",
                "radio activation should select the new value") &&
         ok;
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              19.0f,
              73.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              19.0f,
              73.0f);
    ok = expect(radioInputEvents == 1,
                "clicking an already checked radio should not emit input") &&
         ok;
    ok = expect(browserChoiceControlRuntime.setAttributeById(
                    "mode-a",
                    "checked",
                    ""),
                "programmatic radio checking should update its group") &&
         ok;
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              19.0f,
              46.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              19.0f,
              46.0f);
    ok = expect(radioInputEvents == 1,
                "checking one radio should uncheck its same-name siblings") &&
         ok;
    sendKey(browserChoiceControlRuntime, 0x27);
    ok = expect(radioInputEvents == 2 && checkedRadioValue == "b",
                "radio arrow keys should move focus and selection within the group") &&
         ok;

    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              60.0f,
              59.0f,
              false,
              true);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              60.0f,
              59.0f,
              false,
              true);
    ok = expect(multipleInputEvents == 1 &&
                    multipleValues == std::vector<std::string>{"roads"},
                "Ctrl+click should toggle one multiple-select option") &&
         ok;
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              60.0f,
              19.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              60.0f,
              19.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              60.0f,
              59.0f,
              true);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              60.0f,
              59.0f,
              true);
    ok = expect(multipleInputEvents == 2 &&
                    multipleValues ==
                        std::vector<std::string>{"roads", "labels"},
                "Shift+click should select a range and skip disabled options") &&
         ok;
    sendWheel(browserChoiceControlRuntime, 60.0f, 59.0f, -120.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseDown,
              60.0f,
              59.0f);
    sendMouse(browserChoiceControlRuntime,
              skui::EventType::MouseUp,
              60.0f,
              59.0f);
    ok = expect(multipleInputEvents == 3 &&
                    multipleValues == std::vector<std::string>{"terrain"},
                "multiple select should scroll and select an offscreen option") &&
         ok;
    sendKey(browserChoiceControlRuntime, 'A', false, true);
    ok = expect(multipleInputEvents == 4 &&
                    multipleValues ==
                        std::vector<std::string>{"roads", "labels", "terrain"},
                "Ctrl+A should select every enabled multiple-select option") &&
         ok;
    sendKey(browserChoiceControlRuntime, 0x24);
    sendKey(browserChoiceControlRuntime, 0x20);
    ok = expect(multipleInputEvents == 5 &&
                    multipleValues ==
                        std::vector<std::string>{"labels", "terrain"},
                "keyboard focus and Space should toggle a list option") &&
         ok;

    constexpr std::string_view singleListBoxHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width:100%; height:100%; margin:0; background:#000000; }
    select {
      position:absolute;
      left:10px;
      top:5px;
      width:120px;
      height:75px;
      padding:4px;
      font-size:14px;
      line-height:1;
    }
  </style>
</head>
<body>
  <select id="single-list" size="3">
    <option value="one" selected>One</option>
    <option value="two">Two</option>
    <option value="three">Three</option>
  </select>
</body>
</html>
)html";
    skui::Runtime singleListBoxRuntime(options);
    singleListBoxRuntime.resize(kWidth, kHeight, 1.0f);
    std::string singleListValue;
    singleListBoxRuntime.setElementEventCallback(
        [&](const skui::ElementEvent& event) {
            if (event.id == "single-list" &&
                event.type == skui::ElementEventType::Input) {
                singleListValue = event.value;
            }
        });
    if (!singleListBoxRuntime.loadDocumentFromString(singleListBoxHtml, "")) {
        std::cerr << "single list box load failed: "
                  << singleListBoxRuntime.lastError() << "\n";
        return 1;
    }
    sendMouse(singleListBoxRuntime,
              skui::EventType::MouseDown,
              30.0f,
              59.0f);
    sendMouse(singleListBoxRuntime,
              skui::EventType::MouseUp,
              30.0f,
              59.0f);
    ok = expect(singleListValue == "three",
                "select size greater than one should use a single-select list box") &&
         ok;

    constexpr std::string_view lowContrastGradientHtml = R"html(
<!doctype html>
<html>
<head>
  <style>
    html, body { width:100%; height:100%; margin:0; background:#000000; }
    .gradient {
      position: absolute;
      left: 10px;
      top: 10px;
      width: 120px;
      height: 40px;
      background: linear-gradient(90deg, #102236, #112337);
    }
  </style>
</head>
<body><div class="gradient"></div></body>
</html>
)html";
    skui::Runtime lowContrastGradientRuntime(options);
    lowContrastGradientRuntime.resize(kWidth, kHeight, 1.0f);
    if (!lowContrastGradientRuntime.loadDocumentFromString(
            lowContrastGradientHtml,
            "")) {
        std::cerr << "low contrast gradient load failed: "
                  << lowContrastGradientRuntime.lastError() << "\n";
        return 1;
    }
    std::vector<uint32_t> lowContrastGradientPixels;
    ok = renderPixels(
             lowContrastGradientRuntime,
             lowContrastGradientPixels) &&
         ok;
    int longestGradientColorRun = 0;
    int currentGradientColorRun = 0;
    uint32_t previousGradientColor = 0;
    for (int x = 10; x < 130; ++x) {
        const uint32_t color = pixelAt(lowContrastGradientPixels, x, 30);
        if (x > 10 && color == previousGradientColor) {
            ++currentGradientColorRun;
        } else {
            currentGradientColorRun = 1;
            previousGradientColor = color;
        }
        longestGradientColorRun = std::max(
            longestGradientColorRun,
            currentGradientColorRun);
    }
    ok = expect(
             longestGradientColorRun <= 16,
             "low contrast gradients should dither instead of forming color bands") &&
         ok;

    runSpriteAnimationTest();
    return ok ? 0 : 1;
}
