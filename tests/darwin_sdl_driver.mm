// Test-only peer for verify_darwin_sdl.py. Post only to this process's own
// Cocoa window, without moving the desktop pointer or posting global events.
#import <Cocoa/Cocoa.h>
#include <SDL3/SDL.h>
#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>

namespace artlet::gfx {

namespace {
unsigned sequence;
void reply(const char* message) {
    std::fprintf(stderr, "[window-test %u] %s\n", sequence, message);
}
}  // namespace

bool poll_window_driver(SDL_Window* window, SDL_Renderer* renderer) {
    pollfd fd{STDIN_FILENO, POLLIN, 0};
    if (poll(&fd, 1, 0) <= 0 || !(fd.revents & POLLIN)) return false;
    char line[256];
    if (!std::fgets(line, sizeof(line), stdin)) return false;
    std::istringstream in(line);
    std::string action;
    in >> sequence >> action;
    @autoreleasepool {
        NSWindow* cocoa = (NSWindow*)SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, nullptr);
        if (!cocoa || !cocoa.visible || ![NSThread isMainThread]) {
            reply("FAIL not a visible Cocoa window on the main thread");
            return false;
        }
        if (action == "capture") return true;
        if (action == "focus") {
            reply(cocoa.isKeyWindow && NSApp.isActive && SDL_GetKeyboardFocus() == window
                      ? "focused"
                      : "inactive");
            return false;
        }
        if (action == "size") {
            int w, h, pw, ph;
            SDL_GetWindowSize(window, &w, &h);
            SDL_GetWindowSizeInPixels(window, &pw, &ph);
            std::fprintf(stderr, "[window-test %u] size %d %d %d %d\n", sequence, w, h, pw, ph);
            return false;
        }
        double x, y;
        int key;
        if (action == "resize" && (in >> x >> y)) {
            [cocoa setContentSize:NSMakeSize(x, y)];
        } else if (action == "close") {
            [cocoa performClose:nil];
        } else if (action == "key" && (in >> key)) {
            int ch;
            if (!(in >> ch)) {
                reply("FAIL missing character");
                return false;
            }
            NSString* text = [NSString stringWithFormat:@"%C", (unichar)ch];
            for (auto type : {NSEventTypeKeyDown, NSEventTypeKeyUp}) {
                [NSApp
                    postEvent:[NSEvent keyEventWithType:type
                                                     location:NSZeroPoint
                                                modifierFlags:0
                                                    timestamp:NSProcessInfo.processInfo.systemUptime
                                                 windowNumber:cocoa.windowNumber
                                                      context:nil
                                                   characters:text
                                  charactersIgnoringModifiers:text
                                                    isARepeat:NO
                                                      keyCode:key]
                      atStart:NO];
            }
        } else if (action == "text") {
            std::string value;
            in >> value;
            // Deliver an IME commit to SDL's NSTextInputClient.
            id responder = cocoa.firstResponder;
            if (![responder respondsToSelector:@selector(insertText:replacementRange:)]) {
                reply("FAIL no text input client");
                return false;
            }
            [responder insertText:[NSString stringWithUTF8String:value.c_str()]
                 replacementRange:NSMakeRange(NSNotFound, 0)];
        } else if (action == "drag" || action == "dragBegin" || action == "dragMove" ||
                   action == "dragEnd") {
            double toY;
            if (!(in >> x >> y) || (action == "drag" && !(in >> toY))) {
                reply("FAIL missing drag location");
                return false;
            }
            // AppKit reports the physical button as released between synthetic events.
            // Push a complete drag or a single sample directly to the window's SDL queue.
            if (action != "drag") toY = y;
            for (auto type :
                 {SDL_EVENT_MOUSE_BUTTON_DOWN, SDL_EVENT_MOUSE_MOTION, SDL_EVENT_MOUSE_BUTTON_UP}) {
                if ((action == "dragBegin" && type != SDL_EVENT_MOUSE_BUTTON_DOWN) ||
                    (action == "dragMove" && type != SDL_EVENT_MOUSE_MOTION) ||
                    (action == "dragEnd" && type != SDL_EVENT_MOUSE_BUTTON_UP)) continue;
                SDL_Event event{};
                event.type = type;
                if (type == SDL_EVENT_MOUSE_MOTION) {
                    event.motion.windowID = SDL_GetWindowID(window);
                    event.motion.state = SDL_BUTTON_LMASK;
                    event.motion.x = x;
                    event.motion.y = toY;
                } else {
                    event.button.windowID = SDL_GetWindowID(window);
                    event.button.button = SDL_BUTTON_LEFT;
                    event.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                    event.button.x = x;
                    event.button.y = event.button.down ? y : toY;
                }
                if (!SDL_PushEvent(&event)) {
                    reply("FAIL drag event");
                    return false;
                }
            }
        } else if (action == "wheel") {
            // Use an SDL wheel event so the test never moves the physical pointer.
            float delta;
            if (!(in >> x >> y >> delta)) {
                reply("FAIL missing wheel location");
                return false;
            }
            SDL_Event event{};
            event.type = SDL_EVENT_MOUSE_WHEEL;
            event.wheel.windowID = SDL_GetWindowID(window);
            event.wheel.mouse_x = x;
            event.wheel.mouse_y = y;
            event.wheel.y = delta;
            if (!SDL_PushEvent(&event)) {
                reply("FAIL wheel event");
                return false;
            }
        } else if (in >> x >> y) {
            NSEventType type;
            if (action == "hover")
                type = NSEventTypeMouseMoved;
            else if (action == "down")
                type = NSEventTypeLeftMouseDown;
            else if (action == "up")
                type = NSEventTypeLeftMouseUp;
            else if (action == "rightDown")
                type = NSEventTypeRightMouseDown;
            else if (action == "rightUp")
                type = NSEventTypeRightMouseUp;
            else {
                reply("FAIL invalid mouse event");
                return false;
            }
            NSPoint p = NSMakePoint(x, cocoa.contentView.bounds.size.height - y);
            NSEvent* mouse = [NSEvent mouseEventWithType:type
                                                location:p
                                           modifierFlags:0
                                               timestamp:NSProcessInfo.processInfo.systemUptime
                                            windowNumber:cocoa.windowNumber
                                                 context:nil
                                             eventNumber:sequence
                                              clickCount:1
                                                pressure:1.0];
            // mouseEventWithType sets buttonNumber to zero even for right clicks.
            if (type == NSEventTypeRightMouseDown || type == NSEventTypeRightMouseUp) {
                CGEventRef cg = CGEventCreateCopy(mouse.CGEvent);
                CGEventSetIntegerValueField(cg, kCGMouseEventButtonNumber, 1);
                mouse = [NSEvent eventWithCGEvent:cg];
                CFRelease(cg);
            }
            [NSApp postEvent:mouse atStart:NO];
        } else {
            reply("FAIL unknown command");
            return false;
        }
        reply("OK");
    }
    return false;
}

void capture_window_frame(SDL_Renderer* renderer, SDL_Surface* direct) {
    SDL_Surface* pixels = direct ? direct : SDL_RenderReadPixels(renderer, nullptr);
    if (!pixels) {
        reply(SDL_GetError());
        return;
    }
    bool saved = SDL_SaveBMP(pixels, "window.bmp");
    SDL_DestroySurface(pixels);
    reply(saved ? "captured" : SDL_GetError());
}

}  // namespace artlet::gfx
