#pragma once
#include "../Tool.h"
#include <spdlog/spdlog.h>
#include <vector>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#ifdef CLOSECRAB_HAS_STB_IMAGE
#include "../../utils/ImageUtils_Enhanced.h"
#endif

#ifdef _WIN32
#include <windows.h>
#endif

namespace closecrab {

class ComputerUseTool : public Tool {
public:
    std::string getName() const override { return "ComputerUse"; }
    std::string getDescription() const override {
        return "Control the Windows desktop after the user asks for computer interaction. "
               "Capture the screen for visual inspection, then move or click the mouse, "
               "type text, press keys, or scroll. Computer input requires user approval.";
    }
    std::string getCategory() const override { return "computer"; }
    bool isDestructive() const override { return true; }

    nlohmann::json getInputSchema() const override {
        return {
            {"type", "object"},
            {"properties", {
                {"action", {{"type", "string"}, {"enum", {"screenshot", "click", "type", "move", "scroll", "key"}},
                    {"description", "Action to perform"}}},
                {"x", {{"type", "integer"}, {"description", "X coordinate in the most recent screenshot (for click/move)"}}},
                {"y", {{"type", "integer"}, {"description", "Y coordinate in the most recent screenshot (for click/move)"}}},
                {"text", {{"type", "string"}, {"description", "Text to type (for type action)"}}},
                {"key", {{"type", "string"}, {"description", "Key to press (for key action, e.g. 'enter', 'tab')"}}},
                {"button", {{"type", "string"}, {"description", "Mouse button: left, right, middle"}}},
                {"amount", {{"type", "integer"}, {"description", "Scroll amount (for scroll action)"}}}
            }},
            {"required", {"action"}}
        };
    }

    ValidationResult validateInput(const nlohmann::json& input) const override {
        auto base = Tool::validateInput(input);
        if (!base.valid) return base;
        if (!input.is_object() || !input["action"].is_string())
            return ValidationResult::fail("Action must be a string.");

        const std::string action = input["action"].get<std::string>();
        if (action == "click" || action == "move") {
            for (const char* coordinate : {"x", "y"}) {
                if (!input.contains(coordinate) || !input[coordinate].is_number_integer())
                    return ValidationResult::fail(std::string("A numeric ") + coordinate + " coordinate is required.");
            }
        } else if (action == "type") {
            if (!input.contains("text") || !input["text"].is_string())
                return ValidationResult::fail("Text must be a string.");
        } else if (action == "key") {
            if (!input.contains("key") || !input["key"].is_string())
                return ValidationResult::fail("Key must be a string.");
        } else if (action == "scroll") {
            if (input.contains("amount") && !input["amount"].is_number_integer())
                return ValidationResult::fail("Scroll amount must be an integer.");
        } else if (action != "screenshot") {
            return ValidationResult::fail("Unsupported computer action: " + action);
        }

        if (action == "click" && input.contains("button") && !input["button"].is_string())
            return ValidationResult::fail("Mouse button must be a string.");
        return ValidationResult::ok();
    }

    std::string getActivityDescription(const nlohmann::json& input) const override {
        const std::string action = input.value("action", "");
        if (action == "screenshot") return "Capture the current desktop and share it with the model";
        if (action == "click") return "Click at screenshot coordinates (" +
            std::to_string(jsonInt(input, "x", 0)) + ", " +
            std::to_string(jsonInt(input, "y", 0)) + ")";
        if (action == "move") return "Move the pointer to screenshot coordinates (" +
            std::to_string(jsonInt(input, "x", 0)) + ", " +
            std::to_string(jsonInt(input, "y", 0)) + ")";
        if (action == "type") return "Type text into the currently focused application";
        if (action == "key") return "Press the " + input.value("key", std::string("unknown")) + " key";
        if (action == "scroll") return "Scroll the current application";
        return "Use the Windows desktop";
    }

    ToolResult call(ToolContext& ctx, const nlohmann::json& input) override {
        std::string action = input["action"].get<std::string>();

#ifdef _WIN32
        if (action == "screenshot") {
            return takeScreenshot();
        } else if (action == "click") {
            int x = jsonInt(input, "x", 0);
            int y = jsonInt(input, "y", 0);
            std::string button = input.value("button", "left");
            return doClick(x, y, button);
        } else if (action == "type") {
            std::string text = input.value("text", "");
            return doType(text);
        } else if (action == "move") {
            int x = jsonInt(input, "x", 0);
            int y = jsonInt(input, "y", 0);
            return doMove(x, y);
        } else if (action == "key") {
            std::string key = input.value("key", "");
            return doKey(key);
        } else if (action == "scroll") {
            int amount = jsonInt(input, "amount", 3);
            return doScroll(amount);
        }
#endif
        return ToolResult::fail("Unsupported action: " + action);
    }

private:
#ifdef _WIN32
    ToolResult takeScreenshot() {
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (width <= 0 || height <= 0) return ToolResult::fail("Could not determine screen dimensions.");

        HDC screen = GetDC(nullptr);
        if (!screen) return ToolResult::fail("Could not access the screen.");
        HDC memory = CreateCompatibleDC(screen);
        HBITMAP bitmap = memory ? CreateCompatibleBitmap(screen, width, height) : nullptr;
        if (!memory || !bitmap) {
            if (bitmap) DeleteObject(bitmap);
            if (memory) DeleteDC(memory);
            ReleaseDC(nullptr, screen);
            return ToolResult::fail("Could not allocate a screenshot buffer.");
        }

        HGDIOBJ previous = SelectObject(memory, bitmap);
        const BOOL copied = BitBlt(memory, 0, 0, width, height, screen, left, top,
                                   SRCCOPY | CAPTUREBLT);
        SelectObject(memory, previous);

        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4);
        const int rows = copied ? GetDIBits(screen, bitmap, 0, height, bgra.data(), &info,
                                            DIB_RGB_COLORS) : 0;
        DeleteObject(bitmap);
        DeleteDC(memory);
        ReleaseDC(nullptr, screen);
        if (!copied || rows != height) return ToolResult::fail("Could not capture the screen.");

#ifdef CLOSECRAB_HAS_STB_IMAGE
        std::vector<uint8_t> rgb(static_cast<size_t>(width) * height * 3);
        for (size_t pixel = 0, source = 0; pixel < static_cast<size_t>(width) * height; ++pixel, source += 4) {
            const size_t target = pixel * 3;
            rgb[target] = bgra[source + 2];
            rgb[target + 1] = bgra[source + 1];
            rgb[target + 2] = bgra[source];
        }

        int outputWidth = width;
        int outputHeight = height;
        const unsigned char* pixels = rgb.data();
        std::vector<uint8_t> resized;
        constexpr int maxDimension = 1568;
        if (width > maxDimension || height > maxDimension) {
            const double scale = std::min(static_cast<double>(maxDimension) / width,
                                          static_cast<double>(maxDimension) / height);
            outputWidth = std::max(1, static_cast<int>(width * scale));
            outputHeight = std::max(1, static_cast<int>(height * scale));
            resized.resize(static_cast<size_t>(outputWidth) * outputHeight * 3);
            if (stbir_resize_uint8_linear(rgb.data(), width, height, 0, resized.data(),
                                           outputWidth, outputHeight, 0, 3)) {
                pixels = resized.data();
            } else {
                outputWidth = width;
                outputHeight = height;
            }
        }

        std::vector<uint8_t> jpeg;
        stbi_write_jpg_to_func(jpegWriteCallback, &jpeg, outputWidth, outputHeight, 3, pixels, 82);
        if (jpeg.empty()) return ToolResult::fail("Could not encode the screenshot for the model.");

        ToolResult result = ToolResult::ok("Captured the virtual desktop at " + std::to_string(outputWidth) +
            "x" + std::to_string(outputHeight) + ". The screenshot is attached. Use screenshot pixel coordinates "
            "for the next mouse action. The screenshot maps to the virtual desktop origin (" +
            std::to_string(left) + ", " + std::to_string(top) + ").");
        result.hasContextModification = true;
        result.contextModification = {
            {"action", "add_image"},
            {"media_type", "image/jpeg"},
            {"data", base64Encode(jpeg)}
        };
        return result;
#else
        return ToolResult::fail("Screenshot image encoding is unavailable in this build.");
#endif
    }

    ToolResult doClick(int x, int y, const std::string& button) {
        const auto [screenX, screenY] = screenshotToScreen(x, y);
        if (button != "left" && button != "right" && button != "middle")
            return ToolResult::fail("Mouse button must be left, right, or middle.");
        if (!SetCursorPos(screenX, screenY)) return ToolResult::fail("Windows could not move the cursor.");
        DWORD down = MOUSEEVENTF_LEFTDOWN, up = MOUSEEVENTF_LEFTUP;
        if (button == "right") { down = MOUSEEVENTF_RIGHTDOWN; up = MOUSEEVENTF_RIGHTUP; }
        if (button == "middle") { down = MOUSEEVENTF_MIDDLEDOWN; up = MOUSEEVENTF_MIDDLEUP; }
        INPUT events[2]{};
        for (auto& event : events) event.type = INPUT_MOUSE;
        events[0].mi.dwFlags = down;
        events[1].mi.dwFlags = up;
        if (SendInput(2, events, sizeof(INPUT)) != 2) return ToolResult::fail("Windows rejected the mouse click.");
        return ToolResult::ok("Clicked at (" + std::to_string(x) + "," + std::to_string(y) + ")");
    }

    ToolResult doType(const std::string& text) {
        if (text.empty()) return ToolResult::ok("No text was typed.");
        if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
            return ToolResult::fail("Text is too long to type in one action.");
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                                text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (length <= 0) return ToolResult::fail("Text is not valid UTF-8.");
        std::wstring unicode(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), unicode.data(), length);
        for (wchar_t character : unicode) {
            INPUT events[2]{};
            for (auto& event : events) {
                event.type = INPUT_KEYBOARD;
                event.ki.wScan = static_cast<WORD>(character);
                event.ki.dwFlags = KEYEVENTF_UNICODE;
            }
            events[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            if (SendInput(2, events, sizeof(INPUT)) != 2) {
                return ToolResult::fail("Windows rejected keyboard input.");
            }
        }
        return ToolResult::ok("Typed " + std::to_string(unicode.size()) + " characters.");
    }

    ToolResult doMove(int x, int y) {
        const auto [screenX, screenY] = screenshotToScreen(x, y);
        if (!SetCursorPos(screenX, screenY)) return ToolResult::fail("Windows could not move the cursor.");
        return ToolResult::ok("Moved to (" + std::to_string(x) + "," + std::to_string(y) + ")");
    }

    std::pair<int, int> screenshotToScreen(int x, int y) const {
        const int left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (width <= 0 || height <= 0) return {x, y};

        constexpr int maxDimension = 1568;
        int imageWidth = width;
        int imageHeight = height;
        if (width > maxDimension || height > maxDimension) {
            const double scale = std::min(static_cast<double>(maxDimension) / width,
                                          static_cast<double>(maxDimension) / height);
            imageWidth = std::max(1, static_cast<int>(width * scale));
            imageHeight = std::max(1, static_cast<int>(height * scale));
        }
        const int boundedX = std::clamp(x, 0, imageWidth - 1);
        const int boundedY = std::clamp(y, 0, imageHeight - 1);
        return {left + static_cast<int>(static_cast<int64_t>(boundedX) * width / imageWidth),
                top + static_cast<int>(static_cast<int64_t>(boundedY) * height / imageHeight)};
    }

    ToolResult doKey(const std::string& key) {
        BYTE vk = 0;
        if (key == "enter") vk = VK_RETURN;
        else if (key == "tab") vk = VK_TAB;
        else if (key == "escape") vk = VK_ESCAPE;
        else if (key == "backspace") vk = VK_BACK;
        else if (key == "delete") vk = VK_DELETE;
        else if (key == "up") vk = VK_UP;
        else if (key == "down") vk = VK_DOWN;
        else if (key == "left") vk = VK_LEFT;
        else if (key == "right") vk = VK_RIGHT;
        else return ToolResult::fail("Unknown key: " + key);

        keybd_event(vk, 0, 0, 0);
        keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
        return ToolResult::ok("Pressed key: " + key);
    }

    ToolResult doScroll(int amount) {
        amount = std::clamp(amount, -50, 50);
        mouse_event(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)(amount * WHEEL_DELTA), 0);
        return ToolResult::ok("Scrolled " + std::to_string(amount) + " units");
    }

#endif
};

} // namespace closecrab
