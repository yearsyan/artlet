#import <AppKit/AppKit.h>
#include "include/cef_application_mac.h"
#include "include/wrapper/cef_library_loader.h"

@interface ArtletWebApplication : NSApplication <CefAppProtocol>
@property(nonatomic, assign, getter=isHandlingSendEvent) BOOL handlingSendEvent;
@end

@implementation ArtletWebApplication
- (void)sendEvent:(NSEvent*)event {
    CefScopedSendingEvent scope;
    [super sendEvent:event];
}
@end

int RunBrowser(int argc, char** argv);

int main(int argc, char** argv) {
    @autoreleasepool {
        CefScopedLibraryLoader loader;
        if (!loader.LoadInMain()) return 1;
        [ArtletWebApplication sharedApplication];
        return RunBrowser(argc, argv);
    }
}
