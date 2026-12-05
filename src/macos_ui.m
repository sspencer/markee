// Native macOS integration for Markee:
//   - Menu bar (App, Edit, View, Controls, Window, Help) and System Settings-style Settings window
//   - Menu bar extra (NSStatusItem) with live controls and runtime Dock / Menu Bar presence toggle
//   - NSWindow Spaces, Full-Screen auxiliary, and Pin-to-Desktop behavior
//   - Right-click bezel context menu and Dock right-click menu (applicationDockMenu:)
//   - Open at Login via SMAppService (macOS 13+)
//   - Drag-and-drop (GIF, PNG, images, JSON, text) onto window or Dock icon, plus Cmd-C / Cmd-V clipboard
//   - Native NSSavePanel for snapshots and recorded GIFs
#import <Carbon/Carbon.h>
#import <Cocoa/Cocoa.h>
#import <ServiceManagement/ServiceManagement.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "display.h"
#include "draw.h"
#include "gif.h"
#include "ini.h"
#include "json.h"
#include "keychain.h"
#include "renderer.h"
#include "macos_ui.h"

typedef NSString *_Nullable (^MarkeeValueBlock)(void);

static MarkeeMacUI gUI;
static NSString *gConfigPath;
static __weak NSWindow *gDisplayWindow;
static __weak NSView *gDisplayContentView;
static NSStatusItem *gStatusItem;
static BOOL gStatusRecording;
static BOOL gCurrentShowDock = YES;
static BOOL gCurrentShowTray = YES;
static BOOL gHooksInstalled;
static BOOL gClickThrough;
static BOOL gOptionKeyHeld;
static BOOL gDisplayOccluded;
static BOOL gScreenLocked;
static id gGlobalFlagsMonitor;
static id gLocalFlagsMonitor;
static EventHandlerRef gHotKeyHandler;
static EventHotKeyRef gHotKeys[4];
static BOOL gLiveDockIcon = YES;
static double gLastDockUpdate = -1.0;
static uint64_t gLastDockHash = 0;
static BOOL gLastDockRecBadge = NO;
static char gLastAccessibleText[256];
static NSMutableArray<NSString *> *gPendingURLs;
static NSMutableArray<NSString *> *gPendingFiles;

// Indexed by MarkeePixelShape / MarkeeCaseTheme.
static NSArray<NSString *> *shapeTitles(void) {
    return @[@"Square LEDs", @"Round LEDs", @"SMD chips", @"Marquee bulbs", @"Monochrome LCD",
             @"Vacuum fluorescent", @"Incandescent", @"Gas plasma", @"Colour CRT", @"Flip-dot"];
}
static NSArray<NSString *> *caseTitles(void) {
    return @[@"White", @"Charcoal", @"Orange", @"Retro beige", @"Auto (System)"];
}

static NSString *trimmed(NSString *s) {
    return [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static unsigned clampByte(CGFloat v) {
    long n = lround(v * 255.0);
    return (unsigned)(n < 0 ? 0 : (n > 255 ? 255 : n));
}

static BOOL isAppBundle(void) {
    NSBundle *b = NSBundle.mainBundle;
    return b.bundleIdentifier != nil && [b.bundlePath.pathExtension isEqualToString:@"app"];
}

static BOOL bundleHasLSUIElement(void) {
    id val = [NSBundle.mainBundle objectForInfoDictionaryKey:@"LSUIElement"];
    if ([val isKindOfClass:NSNumber.class]) return [(NSNumber *)val boolValue];
    if ([val isKindOfClass:NSString.class]) return [(NSString *)val boolValue];
    return NO;
}

static NSWindow *resolveDisplayWindow(void) {
    if (gDisplayWindow) return gDisplayWindow;
    if (gUI.window_handle) {
        id candidate = (__bridge id)gUI.window_handle;
        if ([candidate isKindOfClass:NSWindow.class]) {
            gDisplayWindow = (NSWindow *)candidate;
            return gDisplayWindow;
        }
    }
    for (NSWindow *w in NSApp.windows) {
        if (![w isKindOfClass:NSPanel.class] && w.contentView != nil) {
            gDisplayWindow = w;
            return w;
        }
    }
    return nil;
}

static NSWindowLevel utilityWindowLevel(NSWindow *exclude) {
    // Keep utility windows (Settings, Help) at least at normal level even if the display is pinned to desktop,
    // and float above the display when it is always-on-top.
    NSWindowLevel level = NSNormalWindowLevel;
    for (NSWindow *w in NSApp.windows) {
        if (w != exclude && w.isVisible && w.level > level) level = w.level;
    }
    return level;
}

#pragma mark - Display Media Helpers (Drag-and-Drop, Clipboard, Save Panels)

static BOOL loadNSImageToDisplay(NSImage *img) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp || !img) return NO;
    int dw = disp->width;
    int dh = disp->height;
    if (dw <= 0 || dh <= 0) return NO;

    CGImageRef cg = [img CGImageForProposedRect:NULL context:nil hints:nil];
    if (!cg) {
        NSData *tiff = [img TIFFRepresentation];
        if (!tiff) return NO;
        NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
        cg = rep.CGImage;
    }
    if (!cg) return NO;

    size_t sw = CGImageGetWidth(cg);
    size_t sh = CGImageGetHeight(cg);
    if (sw == 0 || sh == 0) return NO;

    size_t rgba_bytes = (size_t)dw * (size_t)dh * 4;
    uint8_t *rgba = calloc(1, rgba_bytes);
    if (!rgba) return NO;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba, (size_t)dw, (size_t)dh, 8, (size_t)dw * 4, cs,
                                             (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) {
        free(rgba);
        return NO;
    }

    // Black backdrop so transparent PNGs/icons look crisp on the LED matrix.
    CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, (CGFloat)dw, (CGFloat)dh));

    // Preserve aspect ratio (contain), centered on the matrix; use nearest-neighbor for exact/upscaled pixel art.
    double sx = (double)dw / (double)sw;
    double sy = (double)dh / (double)sh;
    double scale = sx < sy ? sx : sy;
    CGFloat rw = (CGFloat)((double)sw * scale);
    CGFloat rh = (CGFloat)((double)sh * scale);
    CGFloat rx = ((CGFloat)dw - rw) * 0.5;
    CGFloat ry = ((CGFloat)dh - rh) * 0.5;

    CGContextSetInterpolationQuality(ctx, (sw <= (size_t)dw && sh <= (size_t)dh)
                                              ? kCGInterpolationNone
                                              : kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(rx, ry, rw, rh), cg);
    CGContextRelease(ctx);

    size_t rgb_bytes = (size_t)dw * (size_t)dh * 3;
    uint8_t *rgb = malloc(rgb_bytes);
    if (!rgb) {
        free(rgba);
        return NO;
    }
    for (size_t i = 0, n = (size_t)dw * (size_t)dh; i < n; i++) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
    free(rgba);

    MarkeeResult res = display_set_raw_rgb(disp, rgb, rgb_bytes, true);
    free(rgb);
    return res == MARKEE_OK;
}

static BOOL loadTextToDisplay(NSString *rawText) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp || !rawText.length) return NO;

    NSString *s = trimmed(rawText);
    if (!s.length) return NO;

    // markee:// link
    if ([[s lowercaseString] hasPrefix:@"markee://"] && gUI.open_url) {
        gUI.open_url(s.UTF8String, gUI.user);
        return YES;
    }

    // Raw /draw JSON op list
    if ([s hasPrefix:@"["]) {
        const char *utf8 = s.UTF8String;
        if (utf8 && draw_exec_json_ex(disp, utf8, strlen(utf8), 0.0, 0.0, NULL, NULL, 0)) {
            return YES;
        }
    }

    // Collapse newlines/tabs to single spaces for LED ticker readability.
    NSArray<NSString *> *parts = [s componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet];
    NSMutableArray<NSString *> *nonEmpty = [NSMutableArray array];
    for (NSString *p in parts) {
        NSString *t = trimmed(p);
        if (t.length) [nonEmpty addObject:t];
    }
    NSString *clean = [nonEmpty componentsJoinedByString:@"  "];
    if (!clean.length) return NO;
    if (clean.length > 480) clean = [clean substringToIndex:480];

    const char *utf8 = clean.UTF8String;
    if (!utf8 || !*utf8) return NO;

    int tw = draw_measure_text(utf8, "6x8");
    bool scroll = tw > disp->width - 2;
    int y = disp->height >= 8 ? (disp->height - 8) / 2 : 0;

    char escaped[1024];
    json_escape(utf8, escaped, sizeof(escaped));
    char json[1400];
    int n = snprintf(json, sizeof(json),
                     "[{\"op\":\"clear\",\"color\":\"black\"},"
                     "{\"op\":\"text\",\"y\":%d,\"text\":\"%s\",\"color\":\"warmwhite\","
                     "\"font\":\"6x8\",\"align\":\"center\",\"scroll\":%s}]",
                     y, escaped, scroll ? "true" : "false");
    if (n <= 0 || (size_t)n >= sizeof(json)) return NO;
    return draw_exec_json_ex(disp, json, (size_t)n, 0.0, 0.0, NULL, NULL, 0);
}

static BOOL loadFileDataToDisplay(NSData *data, NSString *extLower) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp || !data.length || data.length > MARKEE_GIF_MAX_BYTES) return NO;

    const uint8_t *bytes = (const uint8_t *)data.bytes;
    size_t len = (size_t)data.length;

    if (gif_has_magic(bytes, len)) {
        return display_load_gif_ex(disp, bytes, len, -1, MARKEE_GIF_FIT_CONTAIN, 1.0,
                                   0, 0, 0, NULL, NULL, 0) == MARKEE_OK;
    }

    if (display_has_png_magic(bytes, len)) {
        if (display_load_png(disp, bytes, len, NULL, NULL) == MARKEE_OK) return YES;
        NSImage *img = [[NSImage alloc] initWithData:data];
        if (img && loadNSImageToDisplay(img)) return YES;
    }

    if ([extLower isEqualToString:@"json"]) {
        if (draw_exec_json_ex(disp, (const char *)bytes, len, 0.0, 0.0, NULL, NULL, 0)) return YES;
    }

    // Try any image format macOS understands (JPEG, WebP, HEIC, TIFF, BMP, PDF, ...).
    NSImage *img = [[NSImage alloc] initWithData:data];
    if (img && loadNSImageToDisplay(img)) return YES;

    // Fallback: small UTF-8 text or JSON file.
    if (len <= 65536 && memchr(bytes, 0, len) == NULL) {
        NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
        if (text.length) return loadTextToDisplay(text);
    }
    return NO;
}

static BOOL loadFilePathToDisplay(NSString *path) {
    if (!path.length) return NO;
    BOOL isDir = NO;
    if (![NSFileManager.defaultManager fileExistsAtPath:path isDirectory:&isDir] || isDir) return NO;
    NSDictionary *attrs = [NSFileManager.defaultManager attributesOfItemAtPath:path error:nil];
    if ([attrs fileSize] > MARKEE_GIF_MAX_BYTES) return NO;
    NSData *data = [NSData dataWithContentsOfFile:path];
    if (!data.length) return NO;
    return loadFileDataToDisplay(data, path.pathExtension.lowercaseString);
}

static BOOL pasteboardHasSupportedContent(NSPasteboard *pb) {
    if (!pb) return NO;
    NSArray<NSPasteboardType> *types = @[
        NSPasteboardTypeFileURL,
        @"com.compuserve.gif",
        NSPasteboardTypePNG,
        NSPasteboardTypeTIFF,
        NSPasteboardTypeString,
    ];
    return [pb availableTypeFromArray:types] != nil;
}

static BOOL loadPasteboardToDisplay(NSPasteboard *pb) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp || !pb) return NO;

    // 1. File URLs (Finder drag or Cmd-C on a file in Finder).
    NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[NSURL.class]
                                               options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    for (NSURL *u in urls) {
        if (u.isFileURL && loadFilePathToDisplay(u.path)) return YES;
    }

    // 2. Animated/static GIF data directly on pasteboard.
    NSData *gifData = [pb dataForType:@"com.compuserve.gif"];
    if (gifData.length && loadFileDataToDisplay(gifData, @"gif")) return YES;

    // 3. PNG data directly on pasteboard.
    NSData *pngData = [pb dataForType:NSPasteboardTypePNG];
    if (pngData.length && loadFileDataToDisplay(pngData, @"png")) return YES;

    // 4. Any NSImage (TIFF, screenshots, images copied from browser/Preview).
    if ([NSImage canInitWithPasteboard:pb]) {
        NSImage *img = [[NSImage alloc] initWithPasteboard:pb];
        if (img && loadNSImageToDisplay(img)) return YES;
    }

    // 5. Plain text, draw JSON, or markee:// URL.
    NSString *text = [pb stringForType:NSPasteboardTypeString];
    if (text.length) return loadTextToDisplay(text);

    return NO;
}

static BOOL saveDataWithPanel(NSData *data, NSString *title, NSString *defaultName, UTType *contentType) {
    if (!data.length) return NO;
    [NSApp activateIgnoringOtherApps:YES];

    NSSavePanel *panel = [NSSavePanel savePanel];
    panel.title = title;
    panel.nameFieldStringValue = defaultName;
    panel.canCreateDirectories = YES;
    panel.extensionHidden = NO;
    if (contentType) {
        panel.allowedContentTypes = @[contentType];
    }
    NSWindow *dw = resolveDisplayWindow();
    if (dw && dw.level >= NSModalPanelWindowLevel) {
        panel.level = dw.level + 1;
    }

    if ([panel runModal] != NSModalResponseOK || !panel.URL) return NO;

    NSError *err = nil;
    if (![data writeToURL:panel.URL options:NSDataWritingAtomic error:&err]) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = [NSString stringWithFormat:@"Couldn't save %@", panel.URL.lastPathComponent];
        alert.informativeText = err.localizedDescription ?: @"Could not write file.";
        [alert runModal];
        return NO;
    }
    return YES;
}

#pragma mark - Settings Window

@interface MarkeeSettingsWindow : NSWindow
@end

@implementation MarkeeSettingsWindow
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    NSEventModifierFlags mods = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    NSString *key = event.charactersIgnoringModifiers.lowercaseString;
    if (mods == NSEventModifierFlagCommand && [key isEqualToString:@"w"]) {
        [self performClose:nil];
        return YES;
    }
    return [super performKeyEquivalent:event];
}

- (void)cancelOperation:(id)sender {
    [self performClose:sender];
}
@end

@interface MarkeeSettingsController : NSObject <NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate>
- (void)show:(id)sender;
- (void)syncWindowLevel;
@end

@implementation MarkeeSettingsController {
    MarkeeConfig _cfg;
    MarkeeSettingsWindow *_window;
    NSTableView *_sidebar;
    NSViewController *_detail;
    NSView *_pane;
    NSArray<NSDictionary<NSString *, NSString *> *> *_sections;
    NSMutableDictionary<NSString *, MarkeeValueBlock> *_values;  // key -> control's current value (nil = unset)
    NSMutableDictionary<NSString *, id> *_written;               // key -> value last loaded/saved (NSNull = unset)
    NSMutableDictionary<NSString *, NSString *> *_sectionOfKey;
    NSString *_buildingSection;
    NSTextField *_brightnessLabel;
    NSTextField *_darkBrightnessLabel;
    NSButton *_alwaysOnTopCheck;
    NSButton *_pinToDesktopCheck;
    NSButton *_trayCheck;
    NSButton *_dockCheck;
    NSButton *_loginItemCheck;
    NSTextField *_loginItemNote;
    NSButton *_loginItemApproveBtn;
    NSButton *_monoTintCheck;
    NSButton *_monoAccentCheck;
    NSColorWell *_monoWell;
}

- (instancetype)init {
    if ((self = [super init])) {
        _sections = @[
            @{@"id": @"display", @"title": @"Display", @"symbol": @"display"},
            @{@"id": @"window", @"title": @"Window", @"symbol": @"macwindow"},
            @{@"id": @"server", @"title": @"Server", @"symbol": @"network"},
            @{@"id": @"startup", @"title": @"Startup", @"symbol": @"power"},
        ];
    }
    return self;
}

#pragma mark - Window

- (void)buildWindow {
    _sidebar = [NSTableView new];
    _sidebar.style = NSTableViewStyleSourceList;
    _sidebar.headerView = nil;
    [_sidebar addTableColumn:[[NSTableColumn alloc] initWithIdentifier:@"section"]];
    _sidebar.dataSource = self;
    _sidebar.delegate = self;
    NSScrollView *scroll = [NSScrollView new];
    scroll.documentView = _sidebar;
    scroll.drawsBackground = NO;
    NSViewController *side = [NSViewController new];
    side.view = scroll;

    _detail = [NSViewController new];
    _detail.view = [NSView new];

    NSSplitViewController *split = [NSSplitViewController new];
    NSSplitViewItem *sideItem = [NSSplitViewItem sidebarWithViewController:side];
    sideItem.canCollapse = NO;
    sideItem.minimumThickness = 180;
    sideItem.maximumThickness = 180;
    [split addSplitViewItem:sideItem];
    [split addSplitViewItem:[NSSplitViewItem splitViewItemWithViewController:_detail]];
    split.view.frame = NSMakeRect(0, 0, 720, 620);

    _window = [[MarkeeSettingsWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 720, 620)
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                            NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _window.contentViewController = split;
    _window.toolbar = [NSToolbar new];  // empty unified toolbar gives the System Settings title bar
    _window.toolbarStyle = NSWindowToolbarStyleUnified;
    _window.releasedWhenClosed = NO;
    _window.delegate = self;
    [_window setContentSize:NSMakeSize(720, 620)];
    [_window center];
}

- (void)syncWindowLevel {
    if (!_window) return;
    _window.level = utilityWindowLevel(_window);
}

- (void)show:(id)sender {
    (void)sender;
    if (!_window) [self buildWindow];
    [self reload];
    [self syncWindowLevel];
    [NSApp activateIgnoringOtherApps:YES];
    [_window makeKeyAndOrderFront:nil];
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    [sender makeFirstResponder:nil];  // commit a text field still being edited
    [[NSColorPanel sharedColorPanel] orderOut:nil];
    return YES;
}

// Re-read config.ini: Settings edits the file on disk (View/Controls menus show live session overrides).
- (void)loadConfig {
    markee_config_defaults(&_cfg);
    (void)markee_config_load_file(gConfigPath.fileSystemRepresentation, &_cfg, NULL, NULL, 0);
}

- (void)reload {
    [_sidebar reloadData];
    NSInteger row = _sidebar.selectedRow >= 0 ? _sidebar.selectedRow : 0;
    [_sidebar selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)row] byExtendingSelection:NO];
    [self showSection:row];
}

- (void)showSection:(NSInteger)row {
    if (row < 0 || row >= (NSInteger)_sections.count) return;
    [_window makeFirstResponder:nil];  // commit a text field still being edited before reloading
    [self loadConfig];
    _values = [NSMutableDictionary dictionary];
    _written = [NSMutableDictionary dictionary];
    _sectionOfKey = [NSMutableDictionary dictionary];
    _alwaysOnTopCheck = nil;
    _pinToDesktopCheck = nil;
    _trayCheck = nil;
    _dockCheck = nil;
    _loginItemCheck = nil;
    _loginItemNote = nil;
    _loginItemApproveBtn = nil;
    _monoTintCheck = nil;
    _monoAccentCheck = nil;
    _monoWell = nil;
    NSString *sid = _sections[(NSUInteger)row][@"id"];
    _buildingSection = sid;
    NSView *pane = [sid isEqualToString:@"display"] ? [self displayPane]
                 : [sid isEqualToString:@"window"]  ? [self windowPane]
                 : [sid isEqualToString:@"server"]  ? [self serverPane]
                                                    : [self startupPane];
    [_pane removeFromSuperview];
    _pane = pane;
    pane.translatesAutoresizingMaskIntoConstraints = NO;
    [_detail.view addSubview:pane];
    NSLayoutGuide *safe = _detail.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [pane.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [pane.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor],
        [pane.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [pane.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
    ]];
    _window.title = _sections[(NSUInteger)row][@"title"];
}

#pragma mark - Sidebar

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tableView {
    (void)tableView;
    return (NSInteger)_sections.count;
}

- (NSView *)tableView:(NSTableView *)tableView viewForTableColumn:(NSTableColumn *)column row:(NSInteger)row {
    (void)tableView;
    (void)column;
    NSDictionary *s = _sections[(NSUInteger)row];
    NSTableCellView *cell = [NSTableCellView new];
    NSImageView *icon = [NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:s[@"symbol"]
                                                                   accessibilityDescription:nil]];
    NSTextField *title = [NSTextField labelWithString:s[@"title"]];
    for (NSView *v in @[icon, title]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [cell addSubview:v];
    }
    cell.imageView = icon;
    cell.textField = title;
    [NSLayoutConstraint activateConstraints:@[
        [icon.leadingAnchor constraintEqualToAnchor:cell.leadingAnchor constant:4],
        [icon.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
        [icon.widthAnchor constraintEqualToConstant:20],
        [title.leadingAnchor constraintEqualToAnchor:icon.trailingAnchor constant:6],
        [title.trailingAnchor constraintLessThanOrEqualToAnchor:cell.trailingAnchor constant:-4],
        [title.centerYAnchor constraintEqualToAnchor:cell.centerYAnchor],
    ]];
    return cell;
}

- (void)tableViewSelectionDidChange:(NSNotification *)notification {
    (void)notification;
    [self showSection:_sidebar.selectedRow];
}

#pragma mark - Saving

- (void)track:(NSString *)key value:(MarkeeValueBlock)value {
    _values[key] = value;
    _written[key] = value() ?: NSNull.null;
    _sectionOfKey[key] = _buildingSection;
}

- (void)changed:(NSControl *)sender {
    NSString *key = sender.identifier;
    if ([key isEqualToString:@"idle_brightness"]) {
        _brightnessLabel.stringValue = [NSString stringWithFormat:@"%ld%%", (long)sender.integerValue];
    } else if ([key isEqualToString:@"dark_mode_brightness"] && _darkBrightnessLabel) {
        long v = (long)sender.integerValue;
        _darkBrightnessLabel.stringValue = v > 0 ? [NSString stringWithFormat:@"%ld%%", v] : @"Off";
    }
    if ([key isEqualToString:@"monochrome"] && _monoTintCheck && _monoAccentCheck && _monoWell) {
        BOOL tintOn = (_monoTintCheck.state == NSControlStateValueOn);
        _monoAccentCheck.enabled = tintOn;
        BOOL useAccent = tintOn && (_monoAccentCheck.state == NSControlStateValueOn);
        _monoWell.enabled = tintOn && !useAccent;
        if (useAccent) {
            uint8_t r = 0, g = 122, b = 255;
            macos_ui_get_accent_color(&r, &g, &b);
            _monoWell.color = [NSColor colorWithSRGBRed:r / 255.0 green:g / 255.0 blue:b / 255.0 alpha:1.0];
        }
    }
    // Keep mutually exclusive window-level options consistent.
    if ([key isEqualToString:@"always_on_top"] && _alwaysOnTopCheck.state == NSControlStateValueOn &&
        _pinToDesktopCheck && _pinToDesktopCheck.state == NSControlStateValueOn) {
        _pinToDesktopCheck.state = NSControlStateValueOff;
        [self commit:@"pin_to_desktop" force:NO];
    } else if ([key isEqualToString:@"pin_to_desktop"] && _pinToDesktopCheck.state == NSControlStateValueOn &&
               _alwaysOnTopCheck && _alwaysOnTopCheck.state == NSControlStateValueOn) {
        _alwaysOnTopCheck.state = NSControlStateValueOff;
        [self commit:@"always_on_top" force:NO];
    }
    // Prevent hiding both the menu bar icon and the Dock icon at once.
    if ([key isEqualToString:@"dock_icon"] && _dockCheck.state == NSControlStateValueOff &&
        _trayCheck && _trayCheck.state == NSControlStateValueOff) {
        _trayCheck.state = NSControlStateValueOn;
        [self commit:@"tray" force:NO];
    } else if ([key isEqualToString:@"tray"] && _trayCheck.state == NSControlStateValueOff &&
               _dockCheck && _dockCheck.state == NSControlStateValueOff) {
        _dockCheck.state = NSControlStateValueOn;
        [self commit:@"dock_icon" force:NO];
    }

    BOOL saved = [self commit:key force:NO];
    // Once a corner replaces a saved X,Y position, remove the stale "Saved position" item.
    if (saved && [key isEqualToString:@"corner"] && _values[key]() && [sender isKindOfClass:NSPopUpButton.class]) {
        NSPopUpButton *p = (NSPopUpButton *)sender;
        if (p.numberOfItems > 0 && p.itemArray.firstObject.representedObject == nil) {
            [p removeItemAtIndex:0];
        }
    }
    // "advertise = <name>" also sets the name; keep it when the checkbox rewrites that line.
    if ([key isEqualToString:@"advertise"] && _values[@"advertise_name"]()) [self commit:@"advertise_name" force:YES];
}

- (BOOL)commit:(NSString *)key force:(BOOL)force {
    NSString *value = _values[key]();
    id old = _written[key];
    if (!force && (value ? [value isEqual:old] : old == NSNull.null)) return NO;

    // Store API token securely in macOS Keychain instead of plaintext config.ini.
    if ([key isEqualToString:@"token"] && markee_keychain_supported()) {
        BOOL kcOK = value.length ? (markee_keychain_set_token(value.UTF8String) ? YES : NO)
                                 : (markee_keychain_delete_token() ? YES : NO);
        if (kcOK) {
            // Remove any legacy plaintext token entry from config.ini.
            (void)markee_config_set_key(gConfigPath.fileSystemRepresentation, "server", "token", NULL, NULL, NULL, 0);
            _written[key] = value ?: NSNull.null;
            if (gUI.setting_changed) gUI.setting_changed(key.UTF8String, gUI.user);
            return YES;
        }
    }

    const char *drop_position[] = {"position", NULL};  // a chosen corner replaces an X,Y position
    char err[512] = {0};
    if (!markee_config_set_key(gConfigPath.fileSystemRepresentation, _sectionOfKey[key].UTF8String,
                               key.UTF8String, value.UTF8String,
                               [key isEqualToString:@"corner"] ? drop_position : NULL, err, sizeof(err))) {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"Couldn't save the setting";
        alert.informativeText = err[0] ? @(err) : [NSString stringWithFormat:@"Could not write %@.", gConfigPath];
        [alert beginSheetModalForWindow:_window completionHandler:^(NSModalResponse r) {
            (void)r;
            [self reload];  // show what is actually on disk
        }];
        return NO;
    }
    _written[key] = value ?: NSNull.null;
    if (gUI.setting_changed) gUI.setting_changed(key.UTF8String, gUI.user);
    if ([key isEqualToString:@"always_on_top"] || [key isEqualToString:@"pin_to_desktop"]) {
        [self syncWindowLevel];
    }
    return YES;
}

#pragma mark - Open at Login (SMAppService)

- (void)refreshLoginItemUI {
    if (!_loginItemCheck) return;
    if (!isAppBundle()) {
        _loginItemCheck.state = NSControlStateValueOff;
        _loginItemCheck.enabled = NO;
        _loginItemNote.stringValue = @"Launch Markee from Markee.app (in /Applications) to manage Open at Login.";
        _loginItemApproveBtn.hidden = YES;
        return;
    }
    if (@available(macOS 13.0, *)) {
        SMAppServiceStatus st = SMAppService.mainAppService.status;
        _loginItemCheck.enabled = YES;
        if (st == SMAppServiceStatusEnabled) {
            _loginItemCheck.state = NSControlStateValueOn;
            _loginItemNote.stringValue = @"Managed in System Settings > General > Login Items.";
            _loginItemApproveBtn.hidden = YES;
        } else if (st == SMAppServiceStatusRequiresApproval) {
            _loginItemCheck.state = NSControlStateValueOn;
            _loginItemNote.stringValue = @"Approve Markee in System Settings > General > Login Items.";
            _loginItemApproveBtn.hidden = NO;
        } else {
            _loginItemCheck.state = NSControlStateValueOff;
            _loginItemNote.stringValue = @"Start Markee automatically when you sign in to macOS.";
            _loginItemApproveBtn.hidden = YES;
        }
    } else {
        _loginItemCheck.state = NSControlStateValueOff;
        _loginItemCheck.enabled = NO;
        _loginItemNote.stringValue = @"Requires macOS 13 or later (use LaunchAgents on macOS 12).";
        _loginItemApproveBtn.hidden = YES;
    }
}

- (void)toggleLoginItem:(NSButton *)sender {
    if (@available(macOS 13.0, *)) {
        NSError *err = nil;
        BOOL ok = NO;
        if (sender.state == NSControlStateValueOn) {
            ok = [SMAppService.mainAppService registerAndReturnError:&err];
        } else {
            ok = [SMAppService.mainAppService unregisterAndReturnError:&err];
        }
        if (!ok && err) {
            NSAlert *alert = [NSAlert new];
            alert.messageText = @"Couldn't update Login Items";
            alert.informativeText = err.localizedDescription ?: @"macOS rejected the login item change.";
            [alert beginSheetModalForWindow:_window completionHandler:^(NSModalResponse r) {
                (void)r;
                [self refreshLoginItemUI];
            }];
            return;
        }
        [self refreshLoginItemUI];
    }
}

- (void)openLoginItemsSettings:(id)sender {
    (void)sender;
    if (@available(macOS 13.0, *)) {
        [SMAppService openSystemSettingsLoginItems];
    }
}

#pragma mark - Controls

- (NSTextField *)label:(NSString *)text {
    return [NSTextField labelWithString:text];
}

- (NSTextField *)note:(NSString *)text {
    NSTextField *n = [NSTextField wrappingLabelWithString:text];
    n.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    n.textColor = NSColor.secondaryLabelColor;
    n.preferredMaxLayoutWidth = 340;
    return n;
}

- (NSButton *)check:(NSString *)title key:(NSString *)key on:(BOOL)on {
    NSButton *b = [NSButton checkboxWithTitle:title target:self action:@selector(changed:)];
    b.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    b.identifier = key;
    __weak NSButton *wb = b;
    [self track:key value:^NSString * { return wb.state == NSControlStateValueOn ? @"true" : @"false"; }];
    return b;
}

- (NSPopUpButton *)popup:(NSArray<NSString *> *)titles
                  values:(NSArray *)values
                selected:(NSString *)selected
                     key:(NSString *)key {
    NSPopUpButton *p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    for (NSUInteger i = 0; i < titles.count; i++) {
        [p addItemWithTitle:titles[i]];
        p.lastItem.representedObject = values[i] == NSNull.null ? nil : values[i];
    }
    NSUInteger idx = [values indexOfObject:selected ?: NSNull.null];
    if (idx != NSNotFound) [p selectItemAtIndex:(NSInteger)idx];
    p.target = self;
    p.action = @selector(changed:);
    p.identifier = key;
    __weak NSPopUpButton *wp = p;
    [self track:key value:^NSString * { return wp.selectedItem.representedObject; }];
    return p;
}

// A text field saved on Return or when focus leaves it; empty removes the key.
- (NSTextField *)field:(id)value key:(NSString *)key width:(CGFloat)width placeholder:(NSString *)placeholder
             formatter:(NSFormatter *)formatter secure:(BOOL)secure track:(BOOL)track {
    NSTextField *f = secure ? [NSSecureTextField new] : [NSTextField new];
    f.formatter = formatter;
    f.objectValue = value ?: @"";
    f.placeholderString = placeholder;
    f.target = self;
    f.action = @selector(changed:);
    f.identifier = key;
    f.cell.sendsActionOnEndEditing = YES;
    f.cell.scrollable = YES;
    if (formatter) f.alignment = NSTextAlignmentRight;
    [f.widthAnchor constraintEqualToConstant:width].active = YES;
    if (track) {
        __weak NSTextField *wf = f;
        [self track:key value:^NSString * {
            NSString *s = trimmed(wf.stringValue);
            return s.length ? s : nil;
        }];
    }
    return f;
}

- (NSNumberFormatter *)numberMin:(double)lo max:(double)hi digits:(NSUInteger)digits {
    NSNumberFormatter *f = [NSNumberFormatter new];
    f.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];  // config.ini wants "1.5", not "1,5"
    f.numberStyle = NSNumberFormatterDecimalStyle;
    f.usesGroupingSeparator = NO;
    f.allowsFloats = digits > 0;
    f.maximumFractionDigits = digits;
    f.minimum = @(lo);
    f.maximum = @(hi);
    return f;
}

- (NSStackView *)row:(NSArray<NSView *> *)views {
    NSStackView *s = [NSStackView stackViewWithViews:views];
    s.spacing = 6;
    s.alignment = NSLayoutAttributeFirstBaseline;
    return s;
}

- (NSArray *)checkRow:(NSButton *)check {
    return @[NSGridCell.emptyContentView, check];
}

- (NSView *)paneWithRows:(NSArray<NSArray *> *)rows footnote:(NSString *)footnote {
    NSGridView *grid = [NSGridView gridViewWithViews:rows];
    grid.translatesAutoresizingMaskIntoConstraints = NO;
    grid.rowSpacing = 11;
    grid.columnSpacing = 8;
    grid.rowAlignment = NSGridRowAlignmentFirstBaseline;
    [grid columnAtIndex:0].xPlacement = NSGridCellPlacementTrailing;
    for (NSInteger i = 0; i < grid.numberOfRows; i++) {
        NSView *control = rows[(NSUInteger)i][1];
        // Sliders and colour wells have no text baseline: centre their row instead.
        BOOL noBaseline = NO;
        if ([control isKindOfClass:NSStackView.class]) {
            for (NSView *v in ((NSStackView *)control).views) {
                noBaseline |= [v isKindOfClass:NSSlider.class] || [v isKindOfClass:NSColorWell.class];
            }
        }
        if (noBaseline) {
            ((NSStackView *)control).alignment = NSLayoutAttributeCenterY;
            [grid rowAtIndex:i].rowAlignment = NSGridRowAlignmentNone;
            [grid rowAtIndex:i].yPlacement = NSGridCellPlacementCenter;
        }
        if ([control isKindOfClass:NSTextField.class] && !((NSTextField *)control).isEditable) {
            [grid rowAtIndex:i].topPadding = -5;  // a hint sits close under its control
        }
    }

    NSView *pane = [NSView new];
    NSTextField *foot = [self note:footnote];
    foot.preferredMaxLayoutWidth = 460;
    for (NSView *v in @[grid, foot]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [pane addSubview:v];
    }
    [NSLayoutConstraint activateConstraints:@[
        [grid.topAnchor constraintEqualToAnchor:pane.topAnchor constant:22],
        [grid.centerXAnchor constraintEqualToAnchor:pane.centerXAnchor],
        [grid.leadingAnchor constraintGreaterThanOrEqualToAnchor:pane.leadingAnchor constant:24],
        [foot.topAnchor constraintGreaterThanOrEqualToAnchor:grid.bottomAnchor constant:16],
        [foot.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor constant:28],
        [foot.trailingAnchor constraintLessThanOrEqualToAnchor:pane.trailingAnchor constant:-28],
        [foot.bottomAnchor constraintEqualToAnchor:pane.bottomAnchor constant:-18],
    ]];
    return pane;
}

#pragma mark - Panes

- (NSView *)displayPane {
    NSNumberFormatter *dim = [self numberMin:MARKEE_MIN_DIM max:MARKEE_MAX_DIM digits:0];
    NSTextField *w = [self field:@(_cfg.width) key:@"resolution" width:56 placeholder:nil formatter:dim secure:NO track:NO];
    NSTextField *h = [self field:@(_cfg.height) key:@"resolution" width:56 placeholder:nil formatter:dim secure:NO track:NO];
    __weak NSTextField *ww = w, *wh = h;
    [self track:@"resolution" value:^NSString * {
        return [NSString stringWithFormat:@"%@x%@", trimmed(ww.stringValue), trimmed(wh.stringValue)];
    }];

    NSMutableArray *shapeValues = [NSMutableArray array];
    for (int i = 0; i < MARKEE_PIXEL_COUNT; i++) [shapeValues addObject:@(renderer_pixel_shape_name((MarkeePixelShape)i))];

    NSButton *tint = [NSButton checkboxWithTitle:@"Tint with one color" target:self action:@selector(changed:)];
    tint.identifier = @"monochrome";
    tint.state = _cfg.mono_enabled ? NSControlStateValueOn : NSControlStateValueOff;
    _monoTintCheck = tint;

    NSButton *accent = [NSButton checkboxWithTitle:@"Use macOS accent color" target:self action:@selector(changed:)];
    accent.identifier = @"monochrome";
    accent.state = (_cfg.mono_enabled && _cfg.mono_accent) ? NSControlStateValueOn : NSControlStateValueOff;
    accent.enabled = _cfg.mono_enabled;
    _monoAccentCheck = accent;

    NSColorWell *well;
    if (@available(macOS 13.0, *)) {
        well = [NSColorWell colorWellWithStyle:NSColorWellStyleMinimal];
    } else {
        well = [NSColorWell new];
    }
    uint8_t wr = _cfg.mono_color.r, wg = _cfg.mono_color.g, wb = _cfg.mono_color.b;
    if (_cfg.mono_accent) macos_ui_get_accent_color(&wr, &wg, &wb);
    well.color = [NSColor colorWithSRGBRed:wr / 255.0 green:wg / 255.0 blue:wb / 255.0 alpha:1];
    well.target = self;
    well.action = @selector(changed:);
    well.identifier = @"monochrome";
    well.enabled = _cfg.mono_enabled && !_cfg.mono_accent;
    _monoWell = well;

    __weak NSButton *wt = tint;
    __weak NSButton *wa = accent;
    __weak NSColorWell *wwell = well;
    [self track:@"monochrome" value:^NSString * {
        if (wt.state != NSControlStateValueOn) return @"off";
        if (wa.state == NSControlStateValueOn) return @"accent";
        NSColor *c = [wwell.color colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        return [NSString stringWithFormat:@"#%02x%02x%02x", clampByte(c.redComponent),
                                          clampByte(c.greenComponent), clampByte(c.blueComponent)];
    }];

    NSSlider *darkSlider = [NSSlider sliderWithValue:_cfg.dark_mode_brightness minValue:0 maxValue:100
                                              target:self action:@selector(changed:)];
    darkSlider.identifier = @"dark_mode_brightness";
    darkSlider.continuous = NO;
    [darkSlider.widthAnchor constraintEqualToConstant:160].active = YES;
    _darkBrightnessLabel = [self label:_cfg.dark_mode_brightness > 0
                                           ? [NSString stringWithFormat:@"%u%%", _cfg.dark_mode_brightness]
                                           : @"Off"];
    __weak NSSlider *wds = darkSlider;
    [self track:@"dark_mode_brightness" value:^NSString * { return [NSString stringWithFormat:@"%ld", (long)wds.integerValue]; }];

    return [self paneWithRows:@[
        @[[self label:@"Resolution:"], [self row:@[w, [self label:@"×"], h, [self label:@"LEDs"]]]],
        @[[self label:@"Zoom:"], [self row:@[[self field:@(_cfg.zoom) key:@"zoom" width:56 placeholder:nil
                                                  formatter:[self numberMin:MARKEE_MIN_ZOOM max:MARKEE_MAX_ZOOM digits:2]
                                                     secure:NO track:YES], [self label:@"×"]]]],
        @[[self label:@"Pixel style:"], [self popup:shapeTitles() values:shapeValues
                                           selected:@(renderer_pixel_shape_name(_cfg.pixel_shape)) key:@"shape"]],
        @[[self label:@"Monochrome:"], [self row:@[tint, well]]],
        [self checkRow:accent],
        @[[self label:@"Dark Mode cap:"], [self row:@[darkSlider, _darkBrightnessLabel]]],
        @[NSGridCell.emptyContentView, [self note:@"Caps LED brightness while macOS is in Dark Mode (0 = Off)."]],
        @[[self label:@"DPI:"], [self field:@((int)_cfg.override_dpi) key:@"dpi" width:56 placeholder:nil
                                   formatter:[self numberMin:0 max:10000 digits:0] secure:NO track:YES]],
        @[NSGridCell.emptyContentView, [self note:@"0 detects the monitor's DPI automatically."]],
    ] footnote:@"Pixel style, monochrome, and Dark Mode cap apply immediately. Resolution, zoom and DPI apply next launch."];
}

- (NSView *)windowPane {
    // Indexed by MarkeeWindowCorner.
    NSArray *cornerValues = @[@"center", @"top-left", @"top-right", @"bottom-left", @"bottom-right",
                              @"top", @"bottom", @"left", @"right"];
    NSArray *titles = @[@"Center", @"Top left", @"Top", @"Top right", @"Left", @"Right",
                        @"Bottom left", @"Bottom", @"Bottom right"];
    NSArray *values = @[@"center", @"top-left", @"top", @"top-right", @"left", @"right",
                        @"bottom-left", @"bottom", @"bottom-right"];
    NSString *selected = cornerValues[(NSUInteger)_cfg.corner];
    if (_cfg.has_position || _cfg.center_x || _cfg.center_y) {
        titles = [@[@"Saved position"] arrayByAddingObjectsFromArray:titles];
        values = [@[NSNull.null] arrayByAddingObjectsFromArray:values];
        selected = nil;
    }

    NSSlider *slider = [NSSlider sliderWithValue:_cfg.idle_brightness minValue:0 maxValue:100
                                          target:self action:@selector(changed:)];
    slider.identifier = @"idle_brightness";
    slider.continuous = NO;
    [slider.widthAnchor constraintEqualToConstant:160].active = YES;
    _brightnessLabel = [self label:[NSString stringWithFormat:@"%u%%", _cfg.idle_brightness]];
    __weak NSSlider *ws = slider;
    [self track:@"idle_brightness" value:^NSString * { return [NSString stringWithFormat:@"%ld", (long)ws.integerValue]; }];

    _alwaysOnTopCheck = [self check:@"Keep above other windows" key:@"always_on_top"
                                 on:(_cfg.always_on_top && !_cfg.pin_to_desktop)];
    _pinToDesktopCheck = [self check:@"Pin to desktop (behind normal windows)" key:@"pin_to_desktop"
                                  on:_cfg.pin_to_desktop];

    return [self paneWithRows:@[
        @[[self label:@"Case:"], [self popup:caseTitles()
                                       values:@[@"white", @"charcoal", @"orange", @"retro", @"auto"]
                                     selected:@(renderer_case_theme_name(_cfg.case_theme)) key:@"case"]],
        [self checkRow:_alwaysOnTopCheck],
        [self checkRow:_pinToDesktopCheck],
        [self checkRow:[self check:@"Show on all Spaces and full-screen apps" key:@"all_spaces" on:_cfg.all_spaces]],
        [self checkRow:[self check:@"Hide from screen sharing and screenshots" key:@"hide_from_capture" on:_cfg.hide_from_capture]],
        [self checkRow:[self check:@"Click-through ghost mode (hold ⌥ Option to interact)" key:@"click_through" on:_cfg.click_through]],
        [self checkRow:[self check:@"Snap to screen edges when dragging" key:@"snap_to_edges" on:_cfg.snap_to_edges]],
        [self checkRow:[self check:@"Borderless floating widget" key:@"borderless" on:_cfg.borderless]],
        @[[self label:@"Position:"], [self popup:titles values:values selected:selected key:@"corner"]],
        [self checkRow:[self check:@"Remember window position on quit" key:@"save_position" on:_cfg.save_position]],
        @[[self label:@"Dim when idle after:"],
          [self row:@[[self field:@((long)_cfg.idle_dim_sec) key:@"idle_dim" width:64 placeholder:nil
                           formatter:[self numberMin:0 max:86400 digits:0] secure:NO track:YES],
                      [self label:@"seconds"]]]],
        @[NSGridCell.emptyContentView, [self note:@"0 never dims."]],
        @[[self label:@"Dimmed brightness:"], [self row:@[slider, _brightnessLabel]]],
        [self checkRow:[self check:@"Wake the screensaver when new content arrives" key:@"wake_on_draw"
                                on:_cfg.wake_on_draw]],
    ] footnote:@"Case, window level, Spaces, and Remember position apply immediately. "
               @"Borderless and idle settings apply the next time Markee starts."];
}

- (NSView *)serverPane {
    NSString *initialToken = _cfg.token[0] ? @(_cfg.token) : @"";
    if (!initialToken.length && markee_keychain_supported()) {
        char kc[256] = {0};
        if (markee_keychain_get_token(kc, sizeof(kc))) {
            initialToken = @(kc);
        }
    }
    return [self paneWithRows:@[
        @[[self label:@"Host:"], [self field:_cfg.host_set ? @(_cfg.host) : nil key:@"host" width:220
                                  placeholder:@MARKEE_DEFAULT_HOST formatter:nil secure:NO track:YES]],
        @[[self label:@"Port:"], [self field:@(_cfg.port) key:@"port" width:70 placeholder:nil
                                  formatter:[self numberMin:0 max:65535 digits:0] secure:NO track:YES]],
        @[NSGridCell.emptyContentView, [self note:@"0 picks a free port."]],
        @[[self label:@"Token:"], [self field:initialToken key:@"token" width:220
                                   placeholder:@"None (no authentication)" formatter:nil secure:YES track:YES]],
        @[NSGridCell.emptyContentView,
          [self note:@"Saved securely in macOS Keychain (not written in plaintext to config.ini)."]],
        @[[self label:@"Label:"], [self field:@(_cfg.label) key:@"label" width:220
                                   placeholder:@"This Mac's name" formatter:nil secure:NO track:YES]],
        [self checkRow:[self check:@"Advertise on the local network (Bonjour)" key:@"advertise" on:_cfg.advertise]],
        @[[self label:@"Bonjour name:"], [self field:@(_cfg.advertise_name) key:@"advertise_name" width:220
                                          placeholder:@"Same as label" formatter:nil secure:NO track:YES]],
    ] footnote:@"Server settings apply the next time Markee starts. Without a token, keep Host on 127.0.0.1; "
               @"advertising without a host set listens on all interfaces. MARKEE_* environment variables "
               @"and command-line flags override these."];
}

- (NSView *)startupPane {
    _loginItemCheck = [NSButton checkboxWithTitle:@"Open Markee at login" target:self action:@selector(toggleLoginItem:)];
    _loginItemNote = [self note:@""];
    _loginItemApproveBtn = [NSButton buttonWithTitle:@"Open Login Items…"
                                              target:self
                                              action:@selector(openLoginItemsSettings:)];
    _loginItemApproveBtn.controlSize = NSControlSizeSmall;
    _loginItemApproveBtn.hidden = YES;
    [self refreshLoginItemUI];

    _trayCheck = [self check:@"Show icon in menu bar" key:@"tray" on:_cfg.tray];
    _dockCheck = [self check:@"Show icon in Dock" key:@"dock_icon" on:_cfg.dock_icon];

    return [self paneWithRows:@[
        @[[self label:@"Login:"], _loginItemCheck],
        @[NSGridCell.emptyContentView, _loginItemNote],
        @[NSGridCell.emptyContentView, _loginItemApproveBtn],
        @[[self label:@"Presence:"], _trayCheck],
        [self checkRow:_dockCheck],
        [self checkRow:[self check:@"Show live LED preview in Dock icon" key:@"live_dock_icon" on:_cfg.live_dock_icon]],
        @[NSGridCell.emptyContentView, [self note:@"At least one of Menu Bar or Dock stays enabled so Settings and Quit stay reachable."]],
        @[[self label:@"At startup:"], [self check:@"Play the demo animation" key:@"demo" on:_cfg.start_demo]],
        [self checkRow:[self check:@"Mute alert sounds" key:@"mute" on:_cfg.mute]],
        @[[self label:@"Shortcuts:"], [self check:@"Enable global shortcuts (⌃⌥M, ⌃⌥G, ⌃⌥Space, ⌃⌥C)"
                                              key:@"global_hotkeys" on:_cfg.global_hotkeys]],
    ] footnote:@"Open at login, Menu Bar/Dock presence, and global shortcuts apply immediately. Demo and mute apply next launch."];
}
@end

#pragma mark - Menus (Main Bar, Status Bar, Context Menu, Dock Menu)

static MarkeeSettingsController *gController;

@interface MarkeeMenuController : NSObject <NSMenuItemValidation, NSMenuDelegate>
@property(nonatomic, strong) NSWindow *helpWindow;
- (NSMenu *)editMenu;
- (NSMenu *)viewMenu;
- (NSMenu *)controlsMenu;
- (NSMenu *)helpMenu;
- (NSMenu *)statusBarMenu;
- (NSMenu *)contextMenu;
- (NSMenu *)dockMenu;
@end

@implementation MarkeeMenuController

- (NSString *)baseURL {
    const char *h = gUI.host && *gUI.host ? gUI.host : "127.0.0.1";
    // A wildcard bind is reachable on loopback; IPv6 literals need brackets.
    if (!strcmp(h, "0.0.0.0")) h = "127.0.0.1";
    if (!strcmp(h, "::")) h = "::1";
    BOOL v6 = strchr(h, ':') != NULL;
    return [NSString stringWithFormat:@"http://%s%s%s:%u", v6 ? "[" : "", h, v6 ? "]" : "", (unsigned)gUI.port];
}

// Menu items carry the command in tag and its argument in representedObject.
- (void)runCommand:(NSMenuItem *)sender {
    gUI.run((MarkeeCommand)sender.tag, [sender.representedObject intValue], gUI.user);
}

- (void)showDisplayWindow:(id)sender {
    (void)sender;
    macos_ui_toggle_display_visibility();
}

- (void)showAbout:(id)sender {
    (void)sender;
    NSString *ver = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"1.1.1";
    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc]
        initWithString:@"Simulated 24-bit RGB LED matrix display with HTTP API, Bonjour, and macOS integration.\n\nhttps://github.com/sspencer/markee"
            attributes:@{
                NSFontAttributeName: [NSFont systemFontOfSize:NSFont.smallSystemFontSize],
                NSForegroundColorAttributeName: NSColor.secondaryLabelColor,
            }];
    NSRange linkRange = [credits.string rangeOfString:@"https://github.com/sspencer/markee"];
    if (linkRange.location != NSNotFound) {
        [credits addAttribute:NSLinkAttributeName
                        value:[NSURL URLWithString:@"https://github.com/sspencer/markee"]
                        range:linkRange];
    }
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:@{
        NSAboutPanelOptionApplicationName: @"Markee",
        NSAboutPanelOptionApplicationVersion: ver,
        NSAboutPanelOptionCredits: credits,
    }];
}

- (void)installCLI:(id)sender {
    (void)sender;
    NSString *exe = NSBundle.mainBundle.executablePath;
    if (!isAppBundle() || !exe.length) {
        NSAlert *a = [NSAlert new];
        a.messageText = @"Launch from Markee.app";
        a.informativeText = @"Install Command-Line Tool is available when running Markee from Markee.app.";
        [a runModal];
        return;
    }

    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *targetDir = [fm isWritableFileAtPath:@"/usr/local/bin"]
                              ? @"/usr/local/bin"
                              : [NSHomeDirectory() stringByAppendingPathComponent:@".local/bin"];
    NSError *err = nil;
    if (![fm createDirectoryAtPath:targetDir withIntermediateDirectories:YES attributes:nil error:&err]) {
        NSAlert *a = [NSAlert new];
        a.messageText = @"Couldn't create CLI directory";
        a.informativeText = err.localizedDescription ?: targetDir;
        [a runModal];
        return;
    }

    NSString *linkPath = [targetDir stringByAppendingPathComponent:@"markee"];
    [fm removeItemAtPath:linkPath error:nil];
    if (![fm createSymbolicLinkAtPath:linkPath withDestinationPath:exe error:&err]) {
        NSAlert *a = [NSAlert new];
        a.messageText = @"Couldn't install markee CLI";
        a.informativeText = err.localizedDescription ?: linkPath;
        [a runModal];
        return;
    }

    const char *pathEnv = getenv("PATH");
    BOOL inPath = pathEnv && strstr(pathEnv, targetDir.UTF8String) != NULL;
    NSAlert *ok = [NSAlert new];
    ok.messageText = @"Installed markee command-line tool";
    ok.informativeText = inPath
        ? [NSString stringWithFormat:@"Linked %@ → %@.\nYou can now run `markee say`, `markee notify`, and hooks from Terminal.", linkPath, exe]
        : [NSString stringWithFormat:@"Linked %@ → %@.\nAdd %@ to your PATH to invoke `markee` from any shell.", linkPath, exe, targetDir];
    [NSApp activateIgnoringOtherApps:YES];
    [ok runModal];
}

- (void)checkForUpdates:(id)sender {
    (void)sender;
    NSURL *url = [NSURL URLWithString:@"https://api.github.com/repos/sspencer/markee/releases/latest"];
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url
                                                       cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                                                   timeoutInterval:8.0];
    [req setValue:@"Markee-macOS" forHTTPHeaderField:@"User-Agent"];
    NSString *curVer = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ?: @"1.1.1";

    [[NSURLSession.sharedSession dataTaskWithRequest:req
                                   completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSApp activateIgnoringOtherApps:YES];
            NSHTTPURLResponse *http = [resp isKindOfClass:NSHTTPURLResponse.class] ? (NSHTTPURLResponse *)resp : nil;
            if (err || !data.length || (http && http.statusCode != 200)) {
                NSAlert *a = [NSAlert new];
                a.messageText = @"Couldn't check for updates";
                a.informativeText = err.localizedDescription ?: @"GitHub Releases did not respond.";
                [a runModal];
                return;
            }
            NSDictionary *obj = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
            NSString *tag = [obj isKindOfClass:NSDictionary.class] ? obj[@"tag_name"] : nil;
            NSString *htmlUrl = [obj isKindOfClass:NSDictionary.class] ? obj[@"html_url"] : nil;
            if (![tag isKindOfClass:NSString.class] || !tag.length) {
                NSAlert *a = [NSAlert new];
                a.messageText = @"You're up to date";
                a.informativeText = [NSString stringWithFormat:@"Markee %@ is installed.", curVer];
                [a runModal];
                return;
            }
            NSString *latest = [tag hasPrefix:@"v"] ? [tag substringFromIndex:1] : tag;
            if ([latest compare:curVer options:NSNumericSearch] == NSOrderedDescending) {
                NSAlert *a = [NSAlert new];
                a.messageText = [NSString stringWithFormat:@"Markee %@ is available", latest];
                a.informativeText = [NSString stringWithFormat:@"You currently have Markee %@ installed.", curVer];
                [a addButtonWithTitle:@"Open Release Page"];
                [a addButtonWithTitle:@"Later"];
                if ([a runModal] == NSAlertFirstButtonReturn) {
                    NSURL *dest = [NSURL URLWithString:([htmlUrl isKindOfClass:NSString.class] && htmlUrl.length)
                                                           ? htmlUrl
                                                           : @"https://github.com/sspencer/markee/releases"];
                    if (dest) [NSWorkspace.sharedWorkspace openURL:dest];
                }
            } else {
                NSAlert *a = [NSAlert new];
                a.messageText = @"You're up to date";
                a.informativeText = [NSString stringWithFormat:@"Markee %@ is the latest version.", curVer];
                [a runModal];
            }
        });
    }] resume];
}

- (void)openSettings:(id)sender {
    if (gController) [gController show:sender];
}

- (void)showClock:(id)sender {
    (void)sender;
    if (gUI.open_url) gUI.open_url("markee://clock", gUI.user);
}

- (void)copyFrameAction:(id)sender {
    (void)sender;
    (void)macos_ui_copy_frame();
}

- (void)pasteClipboardAction:(id)sender {
    (void)sender;
    (void)macos_ui_paste_clipboard();
}

- (void)saveDefaults:(id)sender {
    (void)sender;
    if (gUI.run(MARKEE_CMD_SAVE_DEFAULTS, 0, gUI.user)) return;
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"Couldn't save the display settings";
    alert.informativeText = [NSString stringWithFormat:@"Markee could not write %@.", gConfigPath];
    [alert runModal];
}

- (BOOL)validateMenuItem:(NSMenuItem *)item {
    if (item.action == @selector(saveDefaults:) || item.action == @selector(openConfig:) ||
        item.action == @selector(revealConfig:) || item.action == @selector(openSettings:)) {
        return gConfigPath.length > 0;
    }
    if (item.action == @selector(copyFrameAction:)) {
        return gUI.display != NULL;
    }
    if (item.action == @selector(pasteClipboardAction:)) {
        return gUI.display != NULL && pasteboardHasSupportedContent(NSPasteboard.generalPasteboard);
    }
    if (item.action == @selector(showDisplayWindow:)) {
        NSWindow *w = resolveDisplayWindow();
        item.title = (w && w.isVisible && !w.isMiniaturized) ? @"Hide Display" : @"Show Display";
        return w != nil;
    }
    if (item.action == @selector(installCLI:)) {
        return isAppBundle();
    }
    if (item.action != @selector(runCommand:)) return YES;
    MarkeeAppState s = {0};
    gUI.state(&s, gUI.user);
    BOOL on = NO;
    int arg = [item.representedObject intValue];
    switch ((MarkeeCommand)item.tag) {
        case MARKEE_CMD_SHAPE: on = arg >= 0 && arg == (int)s.shape; break;
        case MARKEE_CMD_CASE: on = arg >= 0 && arg == (int)s.case_theme; break;
        case MARKEE_CMD_MONO: on = s.mono; break;
        case MARKEE_CMD_ON_TOP: on = s.on_top; break;
        case MARKEE_CMD_ALL_SPACES: on = s.all_spaces; break;
        case MARKEE_CMD_PIN_TO_DESKTOP: on = s.pin_to_desktop; break;
        case MARKEE_CMD_HIDE_CAPTURE: on = s.hide_from_capture; break;
        case MARKEE_CMD_CLICK_THROUGH: on = s.click_through; break;
        case MARKEE_CMD_DEMO: on = s.demo; break;
        case MARKEE_CMD_RECORD:
            item.title = s.recording ? @"Stop Recording…" : @"Start Recording";
            break;
        default: break;
    }
    item.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    return YES;
}

- (void)openURLString:(NSString *)url {
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:url]];
}
- (void)openPlayground:(id)sender { (void)sender; [self openURLString:[[self baseURL] stringByAppendingString:@"/ui"]]; }
- (void)openAPIDocs:(id)sender {
    (void)sender;
    [self openURLString:@"https://github.com/sspencer/markee/blob/master/docs/API.md"];
}
- (void)openProject:(id)sender { (void)sender; [self openURLString:@"https://github.com/sspencer/markee"]; }
- (void)openConfig:(id)sender {
    (void)sender;
    NSURL *url = [NSURL fileURLWithPath:gConfigPath];
    if (![NSFileManager.defaultManager fileExistsAtPath:gConfigPath]) {
        [NSFileManager.defaultManager createDirectoryAtURL:url.URLByDeletingLastPathComponent
                               withIntermediateDirectories:YES attributes:nil error:nil];
        NSData *starter = [@"# Markee settings. See Help > Markee Help.\n" dataUsingEncoding:NSUTF8StringEncoding];
        [NSFileManager.defaultManager createFileAtPath:gConfigPath contents:starter
                                            attributes:@{NSFilePosixPermissions: @0600}];
    }
    [NSWorkspace.sharedWorkspace openURLs:@[url]
                     withApplicationAtURL:[NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:@"com.apple.TextEdit"]
                            configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
}
- (void)revealConfig:(id)sender {
    (void)sender;
    NSString *path = gConfigPath;
    NSFileManager *fm = NSFileManager.defaultManager;
    if ([fm fileExistsAtPath:path]) {
        [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:path]]];
    } else {
        [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:path.stringByDeletingLastPathComponent]];
    }
}

static NSString *esc(NSString *s) {
    return [[[s stringByReplacingOccurrencesOfString:@"&" withString:@"&amp;"]
        stringByReplacingOccurrencesOfString:@"<" withString:@"&lt;"]
        stringByReplacingOccurrencesOfString:@">" withString:@"&gt;"];
}

- (NSString *)helpHTML {
    NSString *base = esc([self baseURL]);
    NSString *auth = gUI.token && *gUI.token ? @" -H 'Authorization: Bearer $MARKEE_TOKEN'" : @"";
    NSString *cfg = gConfigPath.length ? esc([gConfigPath stringByAbbreviatingWithTildeInPath])
                                       : @"(none: started with --no-config)";
    NSMutableString *shapes = [NSMutableString string];
    for (int i = 0; i < MARKEE_PIXEL_COUNT; i++) {
        [shapes appendFormat:@"%@%@ (<code>%s</code>)", i ? @", " : @"", shapeTitles()[(NSUInteger)i],
                             renderer_pixel_shape_name((MarkeePixelShape)i)];
    }
    return [NSString stringWithFormat:@
        "<html><head><style>"
        "body{font-family:-apple-system,'Helvetica Neue';font-size:13px;line-height:1.4}"
        "h1{font-size:22px;margin:0 0 4px} h2{font-size:15px;margin:18px 0 4px}"
        "code,pre{font-family:Menlo,monospace;font-size:11.5px}"
        "td{padding:1px 14px 1px 0;vertical-align:top}"
        "</style></head><body>"
        "<h1>Markee</h1>"
        "<p>Markee is a virtual LED matrix display for your desktop. Programs, scripts and AI agents draw "
        "on it through a small HTTP API, so it can show build status, notifications, clocks, timers and "
        "animated GIFs.</p>"

        "<h2>Send something to the display</h2>"
        "<p>Markee is listening at <a href='%@'>%@</a>. From Terminal:</p>"
        "<p><code>curl -X POST%@ %@/draw -d '[{\"op\":\"text\",\"x\":2,\"y\":4,\"text\":\"Hello\"}]'<br>"
        "curl -X POST%@ %@/notify -d '{\"text\":\"Build passed\",\"ttl\":5}'<br>"
        "curl -X POST%@ '%@/alert?sound=chime'</code></p>"
        "<p>You can also drag a GIF, PNG, image, JSON draw file, or text directly onto the display window "
        "or Dock icon, or press <b>&#8984;V</b> to paste from the clipboard (<b>&#8984;C</b> copies the "
        "current frame as PNG).</p>"
        "<p>The <a href='%@/ui'>Web Playground</a> has a live preview, a JSON editor and drag-and-drop for "
        "GIF and PNG files. The command-line client does the same without curl: "
        "<code>markee say</code>, <code>notify</code>, <code>gif</code>, <code>timer</code>, "
        "<code>clock</code>, <code>alert</code>, <code>draw</code>, <code>clear</code> and <code>info</code>.</p>"
        "<p>From Shortcuts, Spotlight, Raycast or Terminal, <code>Markee.app</code> also handles "
        "<code>markee://</code> URLs directly (no port or token needed): "
        "<code>open 'markee://say?text=Hello'</code>, <code>markee://notify?text=Done&amp;ttl=5</code>, "
        "<code>markee://timer/5m</code>, <code>markee://clock</code>, <code>markee://alert/chime</code>, "
        "<code>markee://clear</code>.</p>"

        "<h2>Keyboard shortcuts</h2>"
        "<p>These work while the display window is active, and are also in the menu bar, status icon, "
        "Dock menu, and bezel right-click menu.</p>"
        "<table>"
        "<tr><td><b>P</b></td><td>Next pixel style</td></tr>"
        "<tr><td><b>K</b></td><td>Next case color</td></tr>"
        "<tr><td><b>M</b></td><td>Monochrome on or off</td></tr>"
        "<tr><td><b>T</b></td><td>Keep on top</td></tr>"
        "<tr><td><b>+</b> / <b>&minus;</b></td><td>Brighter / dimmer</td></tr>"
        "<tr><td><b>D</b></td><td>Demo animation on or off</td></tr>"
        "<tr><td><b>C</b></td><td>Clear the display</td></tr>"
        "<tr><td><b>1</b> <b>2</b> <b>3</b></td><td>Play the ding, chime and bell sounds</td></tr>"
        "<tr><td><b>R</b></td><td>Start or stop recording an animated GIF</td></tr>"
        "<tr><td><b>F12</b> / <b>&#8679;&#8984;S</b></td><td>Save a PNG snapshot</td></tr>"
        "<tr><td><b>&#8984;C</b> / <b>&#8984;V</b></td><td>Copy frame / paste image, GIF or text</td></tr>"
        "<tr><td><b>Space</b></td><td>Send an <code>action</code> button event to <code>/events</code></td></tr>"
        "<tr><td><b>Pinch</b></td><td>Resize the display smoothly on a trackpad (snaps near 1&times;)</td></tr>"
        "<tr><td><b>&#8984;S</b></td><td>Save the current look as the default</td></tr>"
        "<tr><td><b>&#8984;,</b></td><td>Settings</td></tr>"
        "</table>"

        "<h2>Pixel styles</h2><p>%@.</p>"

        "<h2>Settings</h2>"
        "<p>Markee &gt; Settings&hellip; edits the config file:<br><code>%@</code><br>"
        "Pixel style, monochrome (including macOS accent color), case color (including Auto Light/Dark), "
        "window level, Spaces, menu bar / Dock presence, Open at Login, and remember position apply at once; "
        "API tokens saved in Settings are stored in the macOS Keychain.</p>"

        "<h2>More information</h2>"
        "<p><a href='https://github.com/sspencer/markee/blob/master/docs/API.md'>HTTP API reference</a><br>"
        "<a href='https://github.com/sspencer/markee/blob/master/docs/pixel-styles.md'>Pixel styles with pictures</a><br>"
        "<a href='https://github.com/sspencer/markee'>Markee on GitHub</a></p>"
        "</body></html>",
        base, base, auth, base, auth, base, auth, base, base, shapes, cfg];
}

- (void)showHelp:(id)sender {
    (void)sender;
    if (!self.helpWindow) {
        NSData *html = [[self helpHTML] dataUsingEncoding:NSUTF8StringEncoding];
        NSMutableAttributedString *text = [[NSMutableAttributedString alloc]
            initWithHTML:html options:@{NSCharacterEncodingDocumentOption: @(NSUTF8StringEncoding)}
            documentAttributes:NULL];
        // HTML import hard-codes black text; use the system label color so dark mode works.
        [text addAttribute:NSForegroundColorAttributeName value:NSColor.labelColor
                     range:NSMakeRange(0, text.length)];

        NSScrollView *scroll = [NSTextView scrollableTextView];
        NSTextView *tv = scroll.documentView;
        tv.editable = NO;
        tv.textContainerInset = NSMakeSize(24, 20);
        [tv.textStorage setAttributedString:text];

        NSWindow *w = [[MarkeeSettingsWindow alloc] initWithContentRect:NSMakeRect(0, 0, 620, 640)
                                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                                        NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                                                backing:NSBackingStoreBuffered
                                                                  defer:NO];
        w.title = @"Markee Help";
        w.contentView = scroll;
        w.releasedWhenClosed = NO;
        w.minSize = NSMakeSize(420, 300);
        [w center];
        self.helpWindow = w;
    }
    self.helpWindow.level = utilityWindowLevel(self.helpWindow);
    [NSApp activateIgnoringOtherApps:YES];
    [self.helpWindow makeKeyAndOrderFront:nil];
}

// Bare key equivalents are shown for reference only: AppKit hands unmodified keys to the display
// window (GLFW/raylib), which runs the shortcut itself, so nothing fires twice.
- (NSMenuItem *)add:(NSMenu *)menu title:(NSString *)title cmd:(MarkeeCommand)cmd arg:(int)arg key:(NSString *)key {
    NSMenuItem *item = [menu addItemWithTitle:title action:@selector(runCommand:) keyEquivalent:key ?: @""];
    item.keyEquivalentModifierMask = 0;
    item.target = self;
    item.tag = cmd;
    item.representedObject = @(arg);
    return item;
}

- (NSMenu *)choiceMenu:(NSString *)title titles:(NSArray<NSString *> *)titles cmd:(MarkeeCommand)cmd
               nextKey:(NSString *)key nextTitle:(NSString *)nextTitle {
    NSMenu *menu = [[NSMenu alloc] initWithTitle:title];
    if (nextTitle) {
        [self add:menu title:nextTitle cmd:cmd arg:-1 key:key];
        [menu addItem:NSMenuItem.separatorItem];
    }
    for (NSUInteger i = 0; i < titles.count; i++) [self add:menu title:titles[i] cmd:cmd arg:(int)i key:nil];
    return menu;
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    if ([menu.title isEqualToString:@"Edit"]) {
        BOOL onDisplay = (NSApp.keyWindow != nil && NSApp.keyWindow == resolveDisplayWindow());
        for (NSMenuItem *it in menu.itemArray) {
            if (it.action == @selector(copy:)) it.title = onDisplay ? @"Copy Frame" : @"Copy";
            else if (it.action == @selector(paste:)) it.title = onDisplay ? @"Paste to Display" : @"Paste";
        }
    }
}

- (NSMenu *)editMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Edit"];
    m.delegate = self;
    [m addItemWithTitle:@"Undo" action:@selector(undo:) keyEquivalent:@"z"];
    NSMenuItem *redo = [m addItemWithTitle:@"Redo" action:@selector(redo:) keyEquivalent:@"Z"];
    redo.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [m addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"];
    [m addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"];
    [m addItemWithTitle:@"Select All" action:@selector(selectAll:) keyEquivalent:@"a"];
    return m;
}

- (NSMenu *)viewMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"View"];
    [m addItemWithTitle:@"Pixel Style" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Pixel Style" titles:shapeTitles() cmd:MARKEE_CMD_SHAPE nextKey:@"p" nextTitle:@"Next Pixel Style"];
    [m addItemWithTitle:@"Case Color" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Case Color" titles:caseTitles() cmd:MARKEE_CMD_CASE nextKey:@"k" nextTitle:@"Next Case Color"];
    [self add:m title:@"Monochrome" cmd:MARKEE_CMD_MONO arg:0 key:@"m"];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Keep on Top" cmd:MARKEE_CMD_ON_TOP arg:0 key:@"t"];
    [self add:m title:@"Pin to Desktop" cmd:MARKEE_CMD_PIN_TO_DESKTOP arg:0 key:nil];
    [self add:m title:@"Show on All Spaces" cmd:MARKEE_CMD_ALL_SPACES arg:0 key:nil];
    [self add:m title:@"Hide from Screen Sharing" cmd:MARKEE_CMD_HIDE_CAPTURE arg:0 key:nil];
    [self add:m title:@"Click-Through (Hold ⌥)" cmd:MARKEE_CMD_CLICK_THROUGH arg:0 key:nil];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Brighter" cmd:MARKEE_CMD_BRIGHTER arg:0 key:@"+"];
    [self add:m title:@"Dimmer" cmd:MARKEE_CMD_DIMMER arg:0 key:@"-"];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Demo Animation" cmd:MARKEE_CMD_DEMO arg:0 key:@"d"];
    [m addItem:NSMenuItem.separatorItem];
    NSMenuItem *save = [m addItemWithTitle:@"Save Display as Default" action:@selector(saveDefaults:) keyEquivalent:@"s"];
    save.target = self;
    save.toolTip = @"Write the pixel style, case color, monochrome and window-level settings to config.ini.";
    return m;
}

- (NSMenu *)controlsMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Controls"];
    [self add:m title:@"Clear Display" cmd:MARKEE_CMD_CLEAR arg:0 key:@"c"];
    [self add:m title:@"Send Action Button Event" cmd:MARKEE_CMD_ACTION arg:0 key:@" "];
    [m addItem:NSMenuItem.separatorItem];
    NSArray *sounds = @[@"Play Ding", @"Play Chime", @"Play Bell"];
    for (int i = 0; i < 3; i++) [self add:m title:sounds[(NSUInteger)i] cmd:MARKEE_CMD_SOUND arg:i + 1 key:@(i + 1).stringValue];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Start Recording" cmd:MARKEE_CMD_RECORD arg:1 key:@"r"];
    NSMenuItem *snap = [m addItemWithTitle:@"Save Snapshot…" action:@selector(runCommand:) keyEquivalent:@"S"];
    snap.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagShift;
    snap.target = self;
    snap.tag = MARKEE_CMD_SNAPSHOT;
    snap.representedObject = @(1);
    return m;
}

- (NSMenu *)helpMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Help"];
    [m addItemWithTitle:@"Markee Help" action:@selector(showHelp:) keyEquivalent:@"?"].target = self;
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Open Web Playground" action:@selector(openPlayground:) keyEquivalent:@""].target = self;
    [m addItemWithTitle:@"HTTP API Reference" action:@selector(openAPIDocs:) keyEquivalent:@""].target = self;
    [m addItemWithTitle:@"Markee on GitHub" action:@selector(openProject:) keyEquivalent:@""].target = self;
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Open Config File" action:@selector(openConfig:) keyEquivalent:@""].target = self;
    [m addItemWithTitle:@"Show Config File in Finder" action:@selector(revealConfig:) keyEquivalent:@""].target = self;
    return m;
}

- (void)populateQuickMenu:(NSMenu *)m includeShow:(BOOL)includeShow includeQuit:(BOOL)includeQuit {
    if (includeShow) {
        [m addItemWithTitle:@"Show Display" action:@selector(showDisplayWindow:) keyEquivalent:@""].target = self;
        [m addItem:NSMenuItem.separatorItem];
    }
    [self add:m title:@"Demo Animation" cmd:MARKEE_CMD_DEMO arg:0 key:nil];
    [m addItemWithTitle:@"Show Clock" action:@selector(showClock:) keyEquivalent:@""].target = self;
    [self add:m title:@"Clear Display" cmd:MARKEE_CMD_CLEAR arg:0 key:nil];
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Pixel Style" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Pixel Style" titles:shapeTitles() cmd:MARKEE_CMD_SHAPE nextKey:nil nextTitle:nil];
    [m addItemWithTitle:@"Case Color" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Case Color" titles:caseTitles() cmd:MARKEE_CMD_CASE nextKey:nil nextTitle:nil];
    [self add:m title:@"Monochrome" cmd:MARKEE_CMD_MONO arg:0 key:nil];
    [self add:m title:@"Brighter" cmd:MARKEE_CMD_BRIGHTER arg:0 key:nil];
    [self add:m title:@"Dimmer" cmd:MARKEE_CMD_DIMMER arg:0 key:nil];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Keep on Top" cmd:MARKEE_CMD_ON_TOP arg:0 key:nil];
    [self add:m title:@"Pin to Desktop" cmd:MARKEE_CMD_PIN_TO_DESKTOP arg:0 key:nil];
    [self add:m title:@"Show on All Spaces" cmd:MARKEE_CMD_ALL_SPACES arg:0 key:nil];
    [self add:m title:@"Hide from Screen Sharing" cmd:MARKEE_CMD_HIDE_CAPTURE arg:0 key:nil];
    [self add:m title:@"Click-Through (Hold ⌥)" cmd:MARKEE_CMD_CLICK_THROUGH arg:0 key:nil];
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Copy Frame" action:@selector(copyFrameAction:) keyEquivalent:@""].target = self;
    [m addItemWithTitle:@"Paste to Display" action:@selector(pasteClipboardAction:) keyEquivalent:@""].target = self;
    [self add:m title:@"Start Recording" cmd:MARKEE_CMD_RECORD arg:1 key:nil];
    [self add:m title:@"Save Snapshot…" cmd:MARKEE_CMD_SNAPSHOT arg:1 key:nil];
    [m addItem:NSMenuItem.separatorItem];
    [m addItemWithTitle:@"Open Web Playground" action:@selector(openPlayground:) keyEquivalent:@""].target = self;
    if (gConfigPath.length) {
        [self add:m title:@"Save Display as Default" cmd:MARKEE_CMD_SAVE_DEFAULTS arg:0 key:nil];
        [m addItemWithTitle:@"Settings…" action:@selector(openSettings:) keyEquivalent:@""].target = self;
    }
    if (includeQuit) {
        [m addItem:NSMenuItem.separatorItem];
        NSMenuItem *quit = [m addItemWithTitle:@"Quit Markee" action:@selector(terminate:) keyEquivalent:@"q"];
        quit.target = NSApp;
    }
}

- (NSMenu *)statusBarMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Markee"];
    [self populateQuickMenu:m includeShow:YES includeQuit:YES];
    return m;
}

- (NSMenu *)contextMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Markee"];
    [self populateQuickMenu:m includeShow:NO includeQuit:YES];
    return m;
}

- (NSMenu *)dockMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"Markee"];
    [self populateQuickMenu:m includeShow:NO includeQuit:NO];
    return m;
}
@end

static MarkeeMenuController *gMenus;

#pragma mark - Status Bar Icon (NSStatusItem)

static NSImage *makeStatusBarIcon(void) {
    NSImage *img = [NSImage imageWithSize:NSMakeSize(20, 18) flipped:NO drawingHandler:^BOOL(NSRect rect) {
        (void)rect;
        // Crisp 18x12 rounded LED enclosure frame with a 5x3 dot-matrix "M" inside.
        NSRect bezel = NSMakeRect(1.0, 3.0, 18.0, 12.0);
        NSBezierPath *frame = [NSBezierPath bezierPathWithRoundedRect:bezel xRadius:2.6 yRadius:2.6];
        frame.lineWidth = 1.4;
        [NSColor.blackColor setStroke];
        [frame stroke];

        // 5x3 "M" pattern inside the enclosure.
        static const uint8_t m_dots[3][5] = {
            {1, 0, 0, 0, 1},
            {1, 1, 0, 1, 1},
            {1, 0, 1, 0, 1},
        };
        [NSColor.blackColor setFill];
        const CGFloat startX = 4.2, startY = 10.6, step = 2.6, dot = 1.6;
        for (int r = 0; r < 3; r++) {
            for (int c = 0; c < 5; c++) {
                if (!m_dots[r][c]) continue;
                NSRect d = NSMakeRect(startX + c * step, startY - r * step, dot, dot);
                [[NSBezierPath bezierPathWithOvalInRect:d] fill];
            }
        }
        return YES;
    }];
    img.template = YES;
    img.accessibilityDescription = @"Markee LED Display";
    return img;
}

static void refreshStatusItemButton(void) {
    if (!gStatusItem || !gStatusItem.button) return;
    NSStatusBarButton *btn = gStatusItem.button;
    btn.image = makeStatusBarIcon();
    btn.imagePosition = gStatusRecording ? NSImageLeft : NSImageOnly;
    if (gStatusRecording) {
        NSDictionary *attrs = @{
            NSForegroundColorAttributeName: NSColor.systemRedColor,
            NSFontAttributeName: [NSFont systemFontOfSize:9.0 weight:NSFontWeightBold],
        };
        btn.attributedTitle = [[NSAttributedString alloc] initWithString:@"●" attributes:attrs];
        btn.toolTip = @"Markee — Recording GIF";
    } else {
        btn.title = @"";
        btn.toolTip = @"Markee";
    }
}

#pragma mark - Runtime Cocoa Hooks (Display View & App Delegate)

static NSDragOperation (*gOrigDraggingEntered)(id, SEL, id<NSDraggingInfo>);
static BOOL (*gOrigPerformDragOperation)(id, SEL, id<NSDraggingInfo>);
static void (*gOrigCopy)(id, SEL, id);
static void (*gOrigPaste)(id, SEL, id);
static BOOL (*gOrigValidateMenuItem)(id, SEL, NSMenuItem *);
static void (*gOrigMagnify)(id, SEL, NSEvent *);
static BOOL (*gOrigIsA11yElem)(id, SEL);
static NSAccessibilityRole (*gOrigA11yRole)(id, SEL);
static NSString *(*gOrigA11yLabel)(id, SEL);
static id (*gOrigA11yValue)(id, SEL);
static NSMenu *(*gOrigDockMenu)(id, SEL, NSApplication *);
static void (*gOrigOpenFiles)(id, SEL, NSApplication *, NSArray<NSString *> *);

static float gPinchBaseZoom = 1.0f;
static float gPinchAccum = 1.0f;
static BOOL gPinchAtBound = NO;
static BOOL gPinchAtUnit = NO;

static void markee_viewMagnify(id self, SEL _cmd, NSEvent *event) {
    if (self == gDisplayContentView && gUI.get_zoom && gUI.set_zoom) {
        if (event.phase == NSEventPhaseBegan) {
            gPinchBaseZoom = gUI.get_zoom(gUI.user);
            gPinchAccum = 1.0f;
            gPinchAtBound = NO;
            gPinchAtUnit = fabsf(gPinchBaseZoom - 1.0f) < 0.01f;
        } else if (event.phase == NSEventPhaseChanged) {
            gPinchAccum *= (float)(1.0 + event.magnification);
            float raw = gPinchBaseZoom * gPinchAccum;
            float target = raw;
            if (fabsf(raw - 1.0f) < 0.03f) {
                target = 1.0f;
                if (!gPinchAtUnit) {
                    [[NSHapticFeedbackManager defaultPerformer]
                        performFeedbackPattern:NSHapticFeedbackPatternAlignment
                               performanceTime:NSHapticFeedbackPerformanceTimeNow];
                    gPinchAtUnit = YES;
                }
            } else {
                gPinchAtUnit = NO;
            }
            BOOL clamped = (target <= MARKEE_MIN_ZOOM || target >= MARKEE_MAX_ZOOM);
            if (clamped && !gPinchAtBound) {
                [[NSHapticFeedbackManager defaultPerformer]
                    performFeedbackPattern:NSHapticFeedbackPatternLevelChange
                           performanceTime:NSHapticFeedbackPerformanceTimeNow];
                gPinchAtBound = YES;
            } else if (!clamped) {
                gPinchAtBound = NO;
            }
            gUI.set_zoom(target, gUI.user);
        }
        return;
    }
    if (gOrigMagnify) gOrigMagnify(self, _cmd, event);
}

static BOOL markee_isAccessibilityElement(id self, SEL _cmd) {
    if (self == gDisplayContentView) return YES;
    return gOrigIsA11yElem ? gOrigIsA11yElem(self, _cmd) : NO;
}

static NSAccessibilityRole markee_accessibilityRole(id self, SEL _cmd) {
    if (self == gDisplayContentView) return NSAccessibilityStaticTextRole;
    return gOrigA11yRole ? gOrigA11yRole(self, _cmd) : NSAccessibilityUnknownRole;
}

static NSString *markee_accessibilityLabel(id self, SEL _cmd) {
    if (self == gDisplayContentView) return @"Markee LED Display";
    return gOrigA11yLabel ? gOrigA11yLabel(self, _cmd) : nil;
}

static id markee_accessibilityValue(id self, SEL _cmd) {
    if (self == gDisplayContentView) {
        char buf[256] = {0};
        if (gUI.display && display_get_accessible_text(gUI.display, buf, sizeof(buf))) {
            return @(buf);
        }
        return @"Blank";
    }
    return gOrigA11yValue ? gOrigA11yValue(self, _cmd) : nil;
}

static NSDragOperation markee_draggingEntered(id self, SEL _cmd, id<NSDraggingInfo> sender) {
    if (self == gDisplayContentView && pasteboardHasSupportedContent([sender draggingPasteboard])) {
        return NSDragOperationCopy;
    }
    return gOrigDraggingEntered ? gOrigDraggingEntered(self, _cmd, sender) : NSDragOperationNone;
}

static BOOL markee_performDragOperation(id self, SEL _cmd, id<NSDraggingInfo> sender) {
    if (self == gDisplayContentView) {
        if (loadPasteboardToDisplay([sender draggingPasteboard])) return YES;
    }
    return gOrigPerformDragOperation ? gOrigPerformDragOperation(self, _cmd, sender) : NO;
}

static void markee_viewCopy(id self, SEL _cmd, id sender) {
    if (self == gDisplayContentView) {
        (void)macos_ui_copy_frame();
        return;
    }
    if (gOrigCopy) gOrigCopy(self, _cmd, sender);
}

static void markee_viewPaste(id self, SEL _cmd, id sender) {
    if (self == gDisplayContentView) {
        (void)macos_ui_paste_clipboard();
        return;
    }
    if (gOrigPaste) gOrigPaste(self, _cmd, sender);
}

static BOOL markee_viewValidateMenuItem(id self, SEL _cmd, NSMenuItem *item) {
    if (self == gDisplayContentView) {
        if (item.action == @selector(copy:)) {
            return gUI.display != NULL;
        }
        if (item.action == @selector(paste:)) {
            return gUI.display != NULL && pasteboardHasSupportedContent(NSPasteboard.generalPasteboard);
        }
    }
    return gOrigValidateMenuItem ? gOrigValidateMenuItem(self, _cmd, item) : NO;
}

static NSMenu *markee_applicationDockMenu(id self, SEL _cmd, NSApplication *sender) {
    (void)self;
    (void)_cmd;
    (void)sender;
    if (gMenus) return [gMenus dockMenu];
    return gOrigDockMenu ? gOrigDockMenu(self, _cmd, sender) : nil;
}

static void markee_applicationOpenFiles(id self, SEL _cmd, NSApplication *sender, NSArray<NSString *> *filenames) {
    BOOL handled = NO;
    for (NSString *path in filenames) {
        if (gUI.display) {
            if (loadFilePathToDisplay(path)) handled = YES;
        } else {
            if (!gPendingFiles) gPendingFiles = [NSMutableArray array];
            [gPendingFiles addObject:path];
            handled = YES;
        }
    }
    if (handled) {
        [sender replyToOpenOrPrint:NSApplicationDelegateReplySuccess];
        return;
    }
    if (gOrigOpenFiles) {
        gOrigOpenFiles(self, _cmd, sender, filenames);
    } else {
        [sender replyToOpenOrPrint:NSApplicationDelegateReplyFailure];
    }
}

static void hookMethod(Class cls, SEL sel, IMP newImp, const char *types, IMP *outOrig) {
    Method m = class_getInstanceMethod(cls, sel);
    if (m) {
        *outOrig = method_getImplementation(m);
        if (!class_addMethod(cls, sel, newImp, method_getTypeEncoding(m))) {
            method_setImplementation(m, newImp);
        }
    } else {
        *outOrig = NULL;
        class_addMethod(cls, sel, newImp, types);
    }
}

static void installWindowAndDelegateHooks(void) {
    if (gHooksInstalled) return;
    gHooksInstalled = YES;

    NSWindow *win = resolveDisplayWindow();
    if (win && win.contentView) {
        gDisplayContentView = win.contentView;
        Class viewCls = object_getClass(gDisplayContentView);
        hookMethod(viewCls, @selector(draggingEntered:), (IMP)markee_draggingEntered, "Q@:@",
                   (IMP *)&gOrigDraggingEntered);
        hookMethod(viewCls, @selector(performDragOperation:), (IMP)markee_performDragOperation, "B@:@",
                   (IMP *)&gOrigPerformDragOperation);
        hookMethod(viewCls, @selector(copy:), (IMP)markee_viewCopy, "v@:@", (IMP *)&gOrigCopy);
        hookMethod(viewCls, @selector(paste:), (IMP)markee_viewPaste, "v@:@", (IMP *)&gOrigPaste);
        hookMethod(viewCls, @selector(validateMenuItem:), (IMP)markee_viewValidateMenuItem, "B@:@",
                   (IMP *)&gOrigValidateMenuItem);
        hookMethod(viewCls, @selector(magnifyWithEvent:), (IMP)markee_viewMagnify, "v@:@",
                   (IMP *)&gOrigMagnify);
        hookMethod(viewCls, @selector(isAccessibilityElement), (IMP)markee_isAccessibilityElement, "B@:",
                   (IMP *)&gOrigIsA11yElem);
        hookMethod(viewCls, @selector(accessibilityRole), (IMP)markee_accessibilityRole, "@@:",
                   (IMP *)&gOrigA11yRole);
        hookMethod(viewCls, @selector(accessibilityLabel), (IMP)markee_accessibilityLabel, "@@:",
                   (IMP *)&gOrigA11yLabel);
        hookMethod(viewCls, @selector(accessibilityValue), (IMP)markee_accessibilityValue, "@@:",
                   (IMP *)&gOrigA11yValue);
        [gDisplayContentView registerForDraggedTypes:@[
            NSPasteboardTypeFileURL,
            @"com.compuserve.gif",
            NSPasteboardTypePNG,
            NSPasteboardTypeTIFF,
            NSPasteboardTypeString,
        ]];
    }

    id<NSApplicationDelegate> del = NSApp.delegate;
    if (del) {
        Class delCls = object_getClass(del);
        hookMethod(delCls, @selector(applicationDockMenu:), (IMP)markee_applicationDockMenu, "@@:@",
                   (IMP *)&gOrigDockMenu);
        hookMethod(delCls, @selector(application:openFiles:), (IMP)markee_applicationOpenFiles, "v@:@@",
                   (IMP *)&gOrigOpenFiles);
    }
}

#pragma mark - System Appearance, Monitor Hot-Plug & Sleep/Wake Observer

static void clampDisplayWindowToVisibleScreens(void) {
    NSWindow *w = resolveDisplayWindow();
    if (!w || !w.isVisible) return;
    NSRect frame = w.frame;
    for (NSScreen *s in NSScreen.screens) {
        NSRect vis = NSIntersectionRect(frame, s.visibleFrame);
        if (vis.size.width >= 40.0 && vis.size.height >= 20.0) {
            return;  // Still clearly visible on a connected display.
        }
    }
    NSScreen *target = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if (!target) return;
    NSRect vf = target.visibleFrame;
    CGFloat nx = frame.origin.x;
    CGFloat ny = frame.origin.y;
    if (nx + frame.size.width > NSMaxX(vf)) nx = NSMaxX(vf) - frame.size.width;
    if (nx < NSMinX(vf)) nx = NSMinX(vf);
    if (ny + frame.size.height > NSMaxY(vf)) ny = NSMaxY(vf) - frame.size.height;
    if (ny < NSMinY(vf)) ny = NSMinY(vf);
    [w setFrameOrigin:NSMakePoint(nx, ny)];
}

@interface MarkeeSystemObserver : NSObject
- (void)start;
- (void)stop;
@end

@implementation MarkeeSystemObserver {
    BOOL _observing;
}

- (void)start {
    if (_observing) return;
    _observing = YES;
    [NSApp addObserver:self
            forKeyPath:@"effectiveAppearance"
               options:NSKeyValueObservingOptionNew | NSKeyValueObservingOptionInitial
               context:NULL];
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserver:self selector:@selector(colorsDidChange:)
               name:NSSystemColorsDidChangeNotification object:nil];
    [nc addObserver:self selector:@selector(screensDidChange:)
               name:NSApplicationDidChangeScreenParametersNotification object:nil];
    NSWindow *dw = resolveDisplayWindow();
    if (dw) {
        [nc addObserver:self selector:@selector(occlusionDidChange:)
                   name:NSWindowDidChangeOcclusionStateNotification object:dw];
        gDisplayOccluded = (dw.occlusionState & NSWindowOcclusionStateVisible) == 0;
    }
    NSNotificationCenter *wc = NSWorkspace.sharedWorkspace.notificationCenter;
    [wc addObserver:self selector:@selector(systemDidWake:)
               name:NSWorkspaceDidWakeNotification object:nil];
    [wc addObserver:self selector:@selector(systemDidWake:)
               name:NSWorkspaceScreensDidWakeNotification object:nil];
    NSDistributedNotificationCenter *dc = NSDistributedNotificationCenter.defaultCenter;
    [dc addObserver:self selector:@selector(screenDidLock:)
               name:@"com.apple.screenIsLocked" object:nil];
    [dc addObserver:self selector:@selector(screenDidUnlock:)
               name:@"com.apple.screenIsUnlocked" object:nil];
}

- (void)stop {
    if (!_observing) return;
    _observing = NO;
    @try {
        [NSApp removeObserver:self forKeyPath:@"effectiveAppearance"];
    } @catch (NSException *ex) {
        (void)ex;
    }
    [NSNotificationCenter.defaultCenter removeObserver:self];
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self];
    [NSDistributedNotificationCenter.defaultCenter removeObserver:self];
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change context:(void *)context {
    (void)object;
    (void)change;
    (void)context;
    if ([keyPath isEqualToString:@"effectiveAppearance"]) {
        renderer_set_system_dark_mode(macos_ui_is_dark_mode());
    }
}

- (void)colorsDidChange:(NSNotification *)note {
    (void)note;
    if (gUI.accent_changed) {
        uint8_t r = 0, g = 122, b = 255;
        macos_ui_get_accent_color(&r, &g, &b);
        gUI.accent_changed(r, g, b, gUI.user);
    }
}

- (void)screensDidChange:(NSNotification *)note {
    (void)note;
    clampDisplayWindowToVisibleScreens();
}

- (void)systemDidWake:(NSNotification *)note {
    (void)note;
    if (gUI.display) display_touch_activity(gUI.display);
}

- (void)occlusionDidChange:(NSNotification *)note {
    NSWindow *w = [note.object isKindOfClass:NSWindow.class] ? (NSWindow *)note.object : resolveDisplayWindow();
    if (!w) return;
    gDisplayOccluded = (w.occlusionState & NSWindowOcclusionStateVisible) == 0;
}

- (void)screenDidLock:(NSNotification *)note {
    (void)note;
    gScreenLocked = YES;
    if (gUI.audio) audio_set_temp_muted(gUI.audio, true);
}

- (void)screenDidUnlock:(NSNotification *)note {
    (void)note;
    gScreenLocked = NO;
    if (gUI.audio) audio_set_temp_muted(gUI.audio, false);
    if (gUI.display) display_touch_activity(gUI.display);
}
@end

static MarkeeSystemObserver *gSysObserver;

bool macos_ui_is_dark_mode(void) {
    NSAppearance *app = NSApp ? NSApp.effectiveAppearance : NSAppearance.currentDrawingAppearance;
    if (!app) return false;
    NSAppearanceName match = [app bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    return [match isEqualToString:NSAppearanceNameDarkAqua] ? true : false;
}

void macos_ui_get_accent_color(uint8_t *r, uint8_t *g, uint8_t *b) {
    NSColor *c = [NSColor.controlAccentColor colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
    if (!c) {
        if (r) *r = 0;
        if (g) *g = 122;
        if (b) *b = 255;
        return;
    }
    if (r) *r = (uint8_t)clampByte(c.redComponent);
    if (g) *g = (uint8_t)clampByte(c.greenComponent);
    if (b) *b = (uint8_t)clampByte(c.blueComponent);
}

void macos_ui_haptic_tap(void) {
    [[NSHapticFeedbackManager defaultPerformer]
        performFeedbackPattern:NSHapticFeedbackPatternGeneric
               performanceTime:NSHapticFeedbackPerformanceTimeNow];
}

static void syncMouseIgnoreState(void) {
    NSWindow *w = resolveDisplayWindow();
    if (!w) return;
    w.ignoresMouseEvents = (gClickThrough && !gOptionKeyHeld);
}

static void stopOptionKeyMonitors(void) {
    if (gGlobalFlagsMonitor) {
        [NSEvent removeMonitor:gGlobalFlagsMonitor];
        gGlobalFlagsMonitor = nil;
    }
    if (gLocalFlagsMonitor) {
        [NSEvent removeMonitor:gLocalFlagsMonitor];
        gLocalFlagsMonitor = nil;
    }
    gOptionKeyHeld = NO;
}

void macos_ui_apply_privacy_and_input(bool hide_from_capture, bool click_through) {
    NSWindow *w = resolveDisplayWindow();
    if (w) {
        w.sharingType = hide_from_capture ? NSWindowSharingNone : NSWindowSharingReadOnly;
    }
    gClickThrough = click_through ? YES : NO;
    if (gClickThrough) {
        gOptionKeyHeld = (NSEvent.modifierFlags & NSEventModifierFlagOption) != 0;
        if (!gGlobalFlagsMonitor) {
            gGlobalFlagsMonitor = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskFlagsChanged
                                                                         handler:^(NSEvent *ev) {
                gOptionKeyHeld = (ev.modifierFlags & NSEventModifierFlagOption) != 0;
                syncMouseIgnoreState();
            }];
        }
        if (!gLocalFlagsMonitor) {
            gLocalFlagsMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskFlagsChanged
                                                                       handler:^NSEvent *(NSEvent *ev) {
                gOptionKeyHeld = (ev.modifierFlags & NSEventModifierFlagOption) != 0;
                syncMouseIgnoreState();
                return ev;
            }];
        }
    } else {
        stopOptionKeyMonitors();
    }
    syncMouseIgnoreState();
}

static OSStatus markeeHotKeyCallback(EventHandlerCallRef nextHandler, EventRef event, void *userData) {
    (void)nextHandler;
    (void)userData;
    EventHotKeyID hkID;
    if (GetEventParameter(event, kEventParamDirectObject, typeEventHotKeyID, NULL,
                          sizeof(hkID), NULL, &hkID) != noErr) {
        return noErr;
    }
    if (hkID.signature != 'MRKE' || !gUI.run) return noErr;
    switch (hkID.id) {
        case 1: gUI.run(MARKEE_CMD_TOGGLE_VISIBILITY, 0, gUI.user); break;
        case 2: gUI.run(MARKEE_CMD_CLICK_THROUGH, 0, gUI.user); break;
        case 3: gUI.run(MARKEE_CMD_ACTION, 0, gUI.user); break;
        case 4: gUI.run(MARKEE_CMD_CLEAR, 0, gUI.user); break;
        default: break;
    }
    return noErr;
}

static void unregisterAllHotKeys(void) {
    for (size_t i = 0; i < 4; i++) {
        if (gHotKeys[i]) {
            UnregisterEventHotKey(gHotKeys[i]);
            gHotKeys[i] = NULL;
        }
    }
}

void macos_ui_set_global_hotkeys(bool enabled) {
    unregisterAllHotKeys();
    if (!enabled) return;

    if (!gHotKeyHandler) {
        EventTypeSpec spec = {kEventClassKeyboard, kEventHotKeyPressed};
        InstallApplicationEventHandler(&markeeHotKeyCallback, 1, &spec, NULL, &gHotKeyHandler);
    }
    static const UInt32 codes[4] = {kVK_ANSI_M, kVK_ANSI_G, kVK_Space, kVK_ANSI_C};
    for (UInt32 i = 0; i < 4; i++) {
        EventHotKeyID hkID = {.signature = 'MRKE', .id = i + 1};
        RegisterEventHotKey(codes[i], controlKey | optionKey, hkID,
                            GetApplicationEventTarget(), 0, &gHotKeys[i]);
    }
}

void macos_ui_toggle_display_visibility(void) {
    NSWindow *w = resolveDisplayWindow();
    if (!w) return;
    if (w.isVisible && !w.isMiniaturized) {
        [w orderOut:nil];
        gDisplayOccluded = YES;
    } else {
        if (w.isMiniaturized) [w deminiaturize:nil];
        gDisplayOccluded = NO;
        [NSApp activateIgnoringOtherApps:YES];
        [w makeKeyAndOrderFront:nil];
    }
}

bool macos_ui_is_power_saving(void) {
    return (gScreenLocked || gDisplayOccluded) ? true : false;
}

void macos_ui_snap_to_edges(float body_x, float body_y, float body_w, float body_h) {
    NSWindow *w = resolveDisplayWindow();
    if (!w || !w.isVisible) return;
    NSScreen *scr = w.screen ?: NSScreen.mainScreen;
    if (!scr) return;

    NSRect f = w.frame;
    NSRect vf = scr.visibleFrame;
    const CGFloat inset = 12.0;
    const CGFloat thresh = 24.0;

    // Visible enclosure bounds in AppKit screen coordinates (bottom-left origin).
    CGFloat left = f.origin.x + (CGFloat)body_x;
    CGFloat right = left + (CGFloat)body_w;
    CGFloat top = NSMaxY(f) - (CGFloat)body_y;
    CGFloat bottom = top - (CGFloat)body_h;

    CGFloat dx = 0.0, dy = 0.0;
    if (fabs(left - (NSMinX(vf) + inset)) <= thresh) {
        dx = (NSMinX(vf) + inset) - left;
    } else if (fabs(right - (NSMaxX(vf) - inset)) <= thresh) {
        dx = (NSMaxX(vf) - inset) - right;
    }
    if (fabs(top - (NSMaxY(vf) - inset)) <= thresh) {
        dy = (NSMaxY(vf) - inset) - top;
    } else if (fabs(bottom - (NSMinY(vf) + inset)) <= thresh) {
        dy = (NSMinY(vf) + inset) - bottom;
    }

    if (fabs(dx) > 0.5 || fabs(dy) > 0.5) {
        [w setFrame:NSOffsetRect(f, dx, dy) display:YES animate:YES];
        [[NSHapticFeedbackManager defaultPerformer]
            performFeedbackPattern:NSHapticFeedbackPatternAlignment
                   performanceTime:NSHapticFeedbackPerformanceTimeNow];
    }
}

void macos_ui_play_system_sound(const char *name, uint8_t volume, void *user) {
    (void)user;
    if (!name || !*name) return;
    NSSound *base = [NSSound soundNamed:@(name)];
    if (!base) return;
    NSSound *snd = [base copy];
    if (!snd) snd = base;
    snd.volume = (float)volume / 100.0f;
    [snd play];
}

#pragma mark - macOS Services Provider ("Send to Markee")

@interface MarkeeServicesProvider : NSObject
- (void)sendToMarkee:(NSPasteboard *)pboard userData:(NSString *)userData error:(NSString **)error;
@end

@implementation MarkeeServicesProvider
- (void)sendToMarkee:(NSPasteboard *)pboard userData:(NSString *)userData error:(NSString **)error {
    (void)userData;
    if (!loadPasteboardToDisplay(pboard)) {
        if (error) *error = @"Markee could not display the selected content.";
    }
}
@end

static MarkeeServicesProvider *gServicesProvider;

#pragma mark - AppleScript Commands (Markee.sdef)

static NSString *stripLeadingHash(NSString *s) {
    if (![s isKindOfClass:NSString.class]) return nil;
    NSString *t = trimmed(s);
    if ([t hasPrefix:@"#"]) t = [t substringFromIndex:1];
    return t.length ? t : nil;
}

static id dispatchScriptURL(NSString *action, NSArray<NSURLQueryItem *> *items, NSScriptCommand *cmd) {
    if (!gUI.open_url) {
        cmd.scriptErrorNumber = errOSAGeneralError;
        cmd.scriptErrorString = @"Markee display is not ready.";
        return nil;
    }
    NSURLComponents *comp = [NSURLComponents new];
    comp.scheme = @"markee";
    comp.host = action;
    if (items.count) comp.queryItems = items;
    NSString *urlStr = comp.URL.absoluteString;
    if (!urlStr.length) {
        cmd.scriptErrorNumber = errOSAGeneralError;
        cmd.scriptErrorString = @"Could not build markee:// command URL.";
        return nil;
    }
    gUI.open_url(urlStr.UTF8String, gUI.user);
    return nil;
}

static void addStrParam(NSMutableArray<NSURLQueryItem *> *items, NSString *name, id val, BOOL isColor) {
    if (![val isKindOfClass:NSString.class]) return;
    NSString *s = isColor ? stripLeadingHash((NSString *)val) : trimmed((NSString *)val);
    if (s.length) [items addObject:[NSURLQueryItem queryItemWithName:name value:s]];
}

@interface MarkeeSayScriptCommand : NSScriptCommand
@end
@implementation MarkeeSayScriptCommand
- (id)performDefaultImplementation {
    NSString *text = [self.directParameter isKindOfClass:NSString.class] ? (NSString *)self.directParameter : nil;
    if (!text.length) {
        self.scriptErrorNumber = errOSAGeneralError;
        self.scriptErrorString = @"Missing text to display.";
        return nil;
    }
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    [q addObject:[NSURLQueryItem queryItemWithName:@"text" value:text]];
    addStrParam(q, @"color", args[@"color"], YES);
    addStrParam(q, @"bg", args[@"bg"], YES);
    addStrParam(q, @"font", args[@"font"], NO);
    addStrParam(q, @"label", args[@"label"], NO);
    addStrParam(q, @"sound", args[@"sound"], NO);
    if ([args[@"scroll"] isKindOfClass:NSNumber.class]) {
        [q addObject:[NSURLQueryItem queryItemWithName:@"scroll"
                                                 value:[(NSNumber *)args[@"scroll"] boolValue] ? @"true" : @"false"]];
    }
    return dispatchScriptURL(@"say", q, self);
}
@end

@interface MarkeeNotifyScriptCommand : NSScriptCommand
@end
@implementation MarkeeNotifyScriptCommand
- (id)performDefaultImplementation {
    NSString *text = [self.directParameter isKindOfClass:NSString.class] ? (NSString *)self.directParameter : nil;
    if (!text.length) {
        self.scriptErrorNumber = errOSAGeneralError;
        self.scriptErrorString = @"Missing notification text.";
        return nil;
    }
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    [q addObject:[NSURLQueryItem queryItemWithName:@"text" value:text]];
    if ([args[@"ttl"] isKindOfClass:NSNumber.class]) {
        [q addObject:[NSURLQueryItem queryItemWithName:@"ttl"
                                                 value:[NSString stringWithFormat:@"%.2f", [(NSNumber *)args[@"ttl"] doubleValue]]]];
    }
    addStrParam(q, @"color", args[@"color"], YES);
    addStrParam(q, @"bg", args[@"bg"], YES);
    addStrParam(q, @"border", args[@"border"], YES);
    addStrParam(q, @"sound", args[@"sound"], NO);
    return dispatchScriptURL(@"notify", q, self);
}
@end

@interface MarkeeClearScriptCommand : NSScriptCommand
@end
@implementation MarkeeClearScriptCommand
- (id)performDefaultImplementation {
    return dispatchScriptURL(@"clear", @[], self);
}
@end

@interface MarkeeClockScriptCommand : NSScriptCommand
@end
@implementation MarkeeClockScriptCommand
- (id)performDefaultImplementation {
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    addStrParam(q, @"format", args[@"format"], NO);
    addStrParam(q, @"color", args[@"color"], YES);
    addStrParam(q, @"bg", args[@"bg"], YES);
    return dispatchScriptURL(@"clock", q, self);
}
@end

@interface MarkeeTimerScriptCommand : NSScriptCommand
@end
@implementation MarkeeTimerScriptCommand
- (id)performDefaultImplementation {
    NSString *dur = [self.directParameter isKindOfClass:NSString.class] ? (NSString *)self.directParameter : nil;
    if (!dur.length) {
        self.scriptErrorNumber = errOSAGeneralError;
        self.scriptErrorString = @"Missing timer duration (e.g. \"5m\").";
        return nil;
    }
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    [q addObject:[NSURLQueryItem queryItemWithName:@"duration" value:dur]];
    addStrParam(q, @"color", args[@"color"], YES);
    addStrParam(q, @"bg", args[@"bg"], YES);
    addStrParam(q, @"sound", args[@"sound"], NO);
    if ([args[@"bar"] isKindOfClass:NSNumber.class]) {
        [q addObject:[NSURLQueryItem queryItemWithName:@"bar"
                                                 value:[(NSNumber *)args[@"bar"] boolValue] ? @"true" : @"false"]];
    }
    return dispatchScriptURL(@"timer", q, self);
}
@end

@interface MarkeeAlertScriptCommand : NSScriptCommand
@end
@implementation MarkeeAlertScriptCommand
- (id)performDefaultImplementation {
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    if ([self.directParameter isKindOfClass:NSString.class]) {
        addStrParam(q, @"sound", self.directParameter, NO);
    }
    if ([args[@"volume"] isKindOfClass:NSNumber.class]) {
        [q addObject:[NSURLQueryItem queryItemWithName:@"volume"
                                                 value:[NSString stringWithFormat:@"%ld", (long)[(NSNumber *)args[@"volume"] integerValue]]]];
    }
    return dispatchScriptURL(@"alert", q, self);
}
@end

@interface MarkeeBrightnessScriptCommand : NSScriptCommand
@end
@implementation MarkeeBrightnessScriptCommand
- (id)performDefaultImplementation {
    if (![self.directParameter isKindOfClass:NSNumber.class]) {
        self.scriptErrorNumber = errOSAGeneralError;
        self.scriptErrorString = @"Expected integer brightness 0..100.";
        return nil;
    }
    long b = [(NSNumber *)self.directParameter integerValue];
    NSURLQueryItem *v = [NSURLQueryItem queryItemWithName:@"value"
                                                    value:[NSString stringWithFormat:@"%ld", b]];
    return dispatchScriptURL(@"brightness", @[v], self);
}
@end

@interface MarkeeDemoScriptCommand : NSScriptCommand
@end
@implementation MarkeeDemoScriptCommand
- (id)performDefaultImplementation {
    NSDictionary *args = self.evaluatedArguments;
    NSMutableArray<NSURLQueryItem *> *q = [NSMutableArray array];
    if ([args[@"active"] isKindOfClass:NSNumber.class]) {
        [q addObject:[NSURLQueryItem queryItemWithName:@"active"
                                                 value:[(NSNumber *)args[@"active"] boolValue] ? @"true" : @"false"]];
    }
    return dispatchScriptURL(@"demo", q, self);
}
@end

#pragma mark - Live Dock Tile Preview (NSDockTile)

@interface MarkeeDockTileView : NSView
- (void)updateWithRGB:(const uint8_t *)rgb width:(int)w height:(int)h brightness:(uint8_t)brightness recording:(BOOL)rec;
@end

@implementation MarkeeDockTileView {
    NSData *_rgbaData;
    int _w;
    int _h;
    BOOL _recording;
}

- (void)updateWithRGB:(const uint8_t *)rgb width:(int)w height:(int)h brightness:(uint8_t)brightness recording:(BOOL)rec {
    if (!rgb || w <= 0 || h <= 0) return;
    size_t n = (size_t)w * (size_t)h;
    NSMutableData *buf = [NSMutableData dataWithLength:n * 4];
    uint8_t *dst = (uint8_t *)buf.mutableBytes;
    const unsigned bscale = (unsigned)brightness;
    for (size_t i = 0; i < n; i++) {
        dst[i * 4 + 0] = (uint8_t)(((unsigned)rgb[i * 3 + 0] * bscale) / 100U);
        dst[i * 4 + 1] = (uint8_t)(((unsigned)rgb[i * 3 + 1] * bscale) / 100U);
        dst[i * 4 + 2] = (uint8_t)(((unsigned)rgb[i * 3 + 2] * bscale) / 100U);
        dst[i * 4 + 3] = 255;
    }
    _rgbaData = buf;
    _w = w;
    _h = h;
    _recording = rec;
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect bounds = self.bounds;
    // Match Apple's macOS icon squircle grid (100/1024 margin).
    CGFloat pad = bounds.size.width * 0.095;
    NSRect body = NSInsetRect(bounds, pad, pad);
    CGFloat radius = body.size.width * 0.22;

    NSBezierPath *bezel = [NSBezierPath bezierPathWithRoundedRect:body xRadius:radius yRadius:radius];
    [[NSColor colorWithSRGBRed:0.16 green:0.16 blue:0.18 alpha:1.0] setFill];
    [bezel fill];
    [[NSColor colorWithSRGBRed:0.32 green:0.32 blue:0.36 alpha:0.9] setStroke];
    bezel.lineWidth = 2.0;
    [bezel stroke];

    NSRect cavity = NSInsetRect(body, body.size.width * 0.085, body.size.height * 0.24);
    NSBezierPath *panel = [NSBezierPath bezierPathWithRoundedRect:cavity xRadius:8.0 yRadius:8.0];
    [NSColor.blackColor setFill];
    [panel fill];

    if (_rgbaData && _w > 0 && _h > 0) {
        CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)_rgbaData);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGImageRef img = CGImageCreate((size_t)_w, (size_t)_h, 8, 32, (size_t)_w * 4, cs,
                                       (CGBitmapInfo)kCGImageAlphaNoneSkipLast | kCGBitmapByteOrder32Big,
                                       prov, NULL, false, kCGRenderingIntentDefault);
        CGColorSpaceRelease(cs);
        CGDataProviderRelease(prov);
        if (img) {
            NSRect inner = NSInsetRect(cavity, 4.0, 4.0);
            CGFloat sx = inner.size.width / (CGFloat)_w;
            CGFloat sy = inner.size.height / (CGFloat)_h;
            CGFloat scale = sx < sy ? sx : sy;
            CGFloat rw = (CGFloat)_w * scale;
            CGFloat rh = (CGFloat)_h * scale;
            CGRect dest = CGRectMake(NSMidX(inner) - rw * 0.5, NSMidY(inner) - rh * 0.5, rw, rh);

            CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
            CGContextSaveGState(ctx);
            CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
            CGContextDrawImage(ctx, dest, img);
            CGContextRestoreGState(ctx);
            CGImageRelease(img);
        }
    }

    if (_recording) {
        CGFloat d = body.size.width * 0.16;
        NSRect dot = NSMakeRect(NSMaxX(body) - d * 1.15, NSMaxY(body) - d * 1.15, d, d);
        [NSColor.systemRedColor setFill];
        [[NSBezierPath bezierPathWithOvalInRect:dot] fill];
    }
}
@end

static MarkeeDockTileView *gDockTileView;

static uint64_t hashDockFrame(const uint8_t *rgb, int w, int h, uint8_t brightness, bool recording) {
    uint64_t hash = 14695981039346656037ULL;
    hash = (hash ^ (uint64_t)w) * 1099511628211ULL;
    hash = (hash ^ (uint64_t)h) * 1099511628211ULL;
    hash = (hash ^ (uint64_t)brightness) * 1099511628211ULL;
    hash = (hash ^ (uint64_t)(recording ? 1 : 0)) * 1099511628211ULL;
    size_t len = (size_t)w * (size_t)h * 3;
    // Sample every 3rd byte when large so hashing stays sub-microsecond.
    size_t step = len > 4096 ? 3 : 1;
    for (size_t i = 0; i < len; i += step) {
        hash = (hash ^ rgb[i]) * 1099511628211ULL;
    }
    return hash;
}

void macos_ui_set_live_dock_icon(bool enabled) {
    gLiveDockIcon = enabled ? YES : NO;
    gLastDockHash = 0;
    gLastDockUpdate = -1.0;
    if (!gLiveDockIcon) {
        NSApp.dockTile.contentView = nil;
        [NSApp.dockTile display];
    }
}

void macos_ui_sync_frame(const uint8_t *rgb, int w, int h, uint8_t brightness,
                         bool recording, double now_sec) {
    // 1. VoiceOver accessibility change notification (only when human-readable display text changes).
    if (gUI.display && gDisplayContentView) {
        char cur[256] = {0};
        if (display_get_accessible_text(gUI.display, cur, sizeof(cur)) &&
            strcmp(cur, gLastAccessibleText) != 0) {
            snprintf(gLastAccessibleText, sizeof(gLastAccessibleText), "%s", cur);
            NSAccessibilityPostNotification(gDisplayContentView, NSAccessibilityValueChangedNotification);
        }
    }

    // 2. Dock badge & throttled live Dock tile preview (~4 Hz, only on frame change).
    if (!gCurrentShowDock) return;
    BOOL rec = recording ? YES : NO;
    if (rec != gLastDockRecBadge) {
        gLastDockRecBadge = rec;
        NSApp.dockTile.badgeLabel = rec ? @"REC" : nil;
    }
    if (!gLiveDockIcon || !rgb || w <= 0 || h <= 0) return;
    if (gLastDockUpdate >= 0.0 && (now_sec - gLastDockUpdate) < 0.25) return;

    uint64_t hval = hashDockFrame(rgb, w, h, brightness, recording);
    if (hval == gLastDockHash) return;
    gLastDockHash = hval;
    gLastDockUpdate = now_sec;

    if (!gDockTileView) {
        gDockTileView = [[MarkeeDockTileView alloc] initWithFrame:NSMakeRect(0, 0, 128, 128)];
    }
    if (NSApp.dockTile.contentView != gDockTileView) {
        NSApp.dockTile.contentView = gDockTileView;
    }
    [gDockTileView updateWithRGB:rgb width:w height:h brightness:brightness recording:rec];
    [NSApp.dockTile display];
}

#pragma mark - URL Scheme Apple Event Handler

@interface MarkeeURLHandler : NSObject
@end

@implementation MarkeeURLHandler
- (void)handleURLEvent:(NSAppleEventDescriptor *)event withReplyEvent:(NSAppleEventDescriptor *)reply {
    (void)reply;
    NSString *url = [[event paramDescriptorForKeyword:keyDirectObject] stringValue];
    if (!url.length) return;
    if (gUI.open_url) {
        gUI.open_url(url.UTF8String, gUI.user);
    } else {
        if (!gPendingURLs) gPendingURLs = [NSMutableArray array];
        [gPendingURLs addObject:url];
    }
}
@end

static MarkeeURLHandler *gURLHandler;

void macos_ui_register_url_handler(void) {
    if (gURLHandler) return;
    gURLHandler = [MarkeeURLHandler new];
    [[NSAppleEventManager sharedAppleEventManager]
        setEventHandler:gURLHandler
            andSelector:@selector(handleURLEvent:withReplyEvent:)
          forEventClass:kInternetEventClass
             andEventID:kAEGetURL];
}

void macos_ui_prepare_app_cwd(void) {
    if (!isAppBundle()) return;
    char cwd[1024] = {0};
    if (getcwd(cwd, sizeof(cwd)) && strcmp(cwd, "/") == 0) {
        const char *home = getenv("HOME");
        if (home && *home) {
            char desktop[1024];
            snprintf(desktop, sizeof(desktop), "%s/Desktop", home);
            if (chdir(desktop) != 0) (void)chdir(home);
        }
    }
}

#pragma mark - Public API

static NSMenuItem *topMenu(NSMenu *menu) {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:menu.title action:NULL keyEquivalent:@""];
    item.submenu = menu;
    return item;
}

void macos_ui_apply_window_behavior(bool always_on_top, bool all_spaces, bool pin_to_desktop, bool borderless) {
    NSWindow *w = resolveDisplayWindow();
    if (!w) return;

    w.hidesOnDeactivate = NO;
    if (borderless) w.hasShadow = NO;

    if (pin_to_desktop) {
        w.level = (NSWindowLevel)(CGWindowLevelForKey(kCGDesktopWindowLevelKey) + 1);
        w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                               NSWindowCollectionBehaviorStationary |
                               NSWindowCollectionBehaviorIgnoresCycle;
    } else {
        w.level = always_on_top ? NSFloatingWindowLevel : NSNormalWindowLevel;
        if (all_spaces) {
            w.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                   NSWindowCollectionBehaviorFullScreenAuxiliary;
        } else {
            w.collectionBehavior = NSWindowCollectionBehaviorDefault;
        }
    }
    if (gController) [gController syncWindowLevel];
}

void macos_ui_apply_app_mode(bool show_dock, bool show_tray) {
    // Keep at least one entry point visible so the user can always reach Settings and Quit.
    if (!show_dock && !show_tray) show_tray = true;
    gCurrentShowDock = show_dock ? YES : NO;
    gCurrentShowTray = show_tray ? YES : NO;

    if (show_tray) {
        if (!gStatusItem && gMenus) {
            gStatusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
            gStatusItem.menu = [gMenus statusBarMenu];
            refreshStatusItemButton();
        }
    } else if (gStatusItem) {
        [[NSStatusBar systemStatusBar] removeStatusItem:gStatusItem];
        gStatusItem = nil;
    }

    NSApplicationActivationPolicy want =
        show_dock ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
    if (NSApp.activationPolicy != want) {
        [NSApp setActivationPolicy:want];
        if (want == NSApplicationActivationPolicyRegular) {
            [NSApp activateIgnoringOtherApps:YES];
        }
    }
}

void macos_ui_update_status_item(bool recording) {
    BOOL rec = recording ? YES : NO;
    if (rec == gStatusRecording) return;
    gStatusRecording = rec;
    refreshStatusItemButton();
}

void macos_ui_show_context_menu(void) {
    if (!gMenus) return;
    NSMenu *menu = [gMenus contextMenu];
    [menu popUpMenuPositioningItem:nil atLocation:NSEvent.mouseLocation inView:nil];
}

bool macos_ui_copy_frame(void) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp) return false;
    uint8_t *png = NULL;
    size_t len = 0;
    if (display_encode_png(disp, &png, &len) != MARKEE_OK || !png || len == 0) {
        display_free_buffer(png);
        return false;
    }
    NSData *pngData = [NSData dataWithBytes:png length:len];
    display_free_buffer(png);

    NSPasteboard *pb = NSPasteboard.generalPasteboard;
    [pb clearContents];
    [pb setData:pngData forType:NSPasteboardTypePNG];
    NSImage *img = [[NSImage alloc] initWithData:pngData];
    NSData *tiff = img ? [img TIFFRepresentation] : nil;
    if (tiff.length) [pb setData:tiff forType:NSPasteboardTypeTIFF];
    return true;
}

bool macos_ui_paste_clipboard(void) {
    return loadPasteboardToDisplay(NSPasteboard.generalPasteboard) ? true : false;
}

bool macos_ui_open_file(const char *path) {
    if (!path || !*path) return false;
    return loadFilePathToDisplay(@(path)) ? true : false;
}

bool macos_ui_save_snapshot_panel(void) {
    MarkeeDisplay *disp = gUI.display;
    if (!disp) return false;
    uint8_t *png = NULL;
    size_t len = 0;
    if (display_encode_png(disp, &png, &len) != MARKEE_OK || !png || len == 0) {
        display_free_buffer(png);
        return false;
    }
    NSData *data = [NSData dataWithBytes:png length:len];
    display_free_buffer(png);
    return saveDataWithPanel(data, @"Save Markee Snapshot", @"markee-snapshot.png", UTTypePNG) ? true : false;
}

bool macos_ui_save_gif_panel(const uint8_t *gif_data, size_t gif_len) {
    if (!gif_data || gif_len == 0) return false;
    NSData *data = [NSData dataWithBytes:gif_data length:gif_len];
    return saveDataWithPanel(data, @"Save Markee Recording", @"markee-recording.gif", UTTypeGIF) ? true : false;
}

void macos_ui_install(const MarkeeMacUI *ui) {
    macos_ui_register_url_handler();
    NSMenu *bar = NSApp.mainMenu;
    NSMenu *appMenu = bar.itemArray.firstObject.submenu;
    if (!appMenu || !ui || gMenus) return;
    gUI = *ui;
    gConfigPath = ui->config_path && *ui->config_path ? @(ui->config_path) : @"";
    gMenus = [MarkeeMenuController new];

    if (gUI.open_url && gPendingURLs.count) {
        NSArray<NSString *> *queued = [gPendingURLs copy];
        gPendingURLs = nil;
        for (NSString *url in queued) gUI.open_url(url.UTF8String, gUI.user);
    }
    if (gUI.display && gPendingFiles.count) {
        NSArray<NSString *> *queued = [gPendingFiles copy];
        gPendingFiles = nil;
        for (NSString *path in queued) (void)loadFilePathToDisplay(path);
    }

    // Wire About Markee to our rich About panel and add Check for Updates / Install CLI.
    if (appMenu.numberOfItems > 0) {
        NSMenuItem *aboutItem = [appMenu itemAtIndex:0];
        aboutItem.title = @"About Markee";
        aboutItem.target = gMenus;
        aboutItem.action = @selector(showAbout:);
    }
    NSInteger insertAt = appMenu.numberOfItems >= 1 ? 1 : 0;
    NSMenuItem *checkUpd = [[NSMenuItem alloc] initWithTitle:@"Check for Updates…"
                                                      action:@selector(checkForUpdates:)
                                               keyEquivalent:@""];
    checkUpd.target = gMenus;
    [appMenu insertItem:checkUpd atIndex:insertAt++];
    if (isAppBundle()) {
        NSMenuItem *cliItem = [[NSMenuItem alloc] initWithTitle:@"Install Command-Line Tool…"
                                                         action:@selector(installCLI:)
                                                  keyEquivalent:@""];
        cliItem.target = gMenus;
        [appMenu insertItem:cliItem atIndex:insertAt++];
    }

    if (gConfigPath.length) {
        gController = [MarkeeSettingsController new];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"Settings…" action:@selector(show:) keyEquivalent:@","];
        item.target = gController;
        // Skip the separator after About/Check for Updates/Install CLI if present.
        if (insertAt < appMenu.numberOfItems && [appMenu itemAtIndex:insertAt].isSeparatorItem) {
            insertAt++;
        } else {
            [appMenu insertItem:NSMenuItem.separatorItem atIndex:insertAt++];
        }
        [appMenu insertItem:item atIndex:insertAt++];
        [appMenu insertItem:NSMenuItem.separatorItem atIndex:insertAt];
    }

    // Standard Mac order: App, Edit, View, Controls, Window, Help.
    NSInteger windowAt = [bar indexOfItemWithSubmenu:NSApp.windowsMenu];
    if (windowAt < 0) windowAt = bar.numberOfItems;
    [bar insertItem:topMenu([gMenus editMenu]) atIndex:windowAt];
    [bar insertItem:topMenu([gMenus viewMenu]) atIndex:windowAt + 1];
    [bar insertItem:topMenu([gMenus controlsMenu]) atIndex:windowAt + 2];
    NSMenu *help = [gMenus helpMenu];
    [bar addItem:topMenu(help)];
    NSApp.helpMenu = help;

    installWindowAndDelegateHooks();

    if (!gSysObserver) gSysObserver = [MarkeeSystemObserver new];
    [gSysObserver start];

    if (gUI.audio) {
        audio_set_system_sound_handler(gUI.audio, macos_ui_play_system_sound, NULL);
    }

    if (!gServicesProvider) gServicesProvider = [MarkeeServicesProvider new];
    NSApp.servicesProvider = gServicesProvider;
    if (isAppBundle()) NSUpdateDynamicServices();

    bool effective_dock = ui->show_dock;
    if (!ui->dock_explicit && bundleHasLSUIElement()) effective_dock = false;
    macos_ui_apply_app_mode(effective_dock, ui->show_tray);
    macos_ui_apply_window_behavior(ui->always_on_top, ui->all_spaces, ui->pin_to_desktop, ui->borderless);
    macos_ui_apply_privacy_and_input(ui->hide_from_capture, ui->click_through);
    macos_ui_set_global_hotkeys(ui->global_hotkeys);
    macos_ui_set_live_dock_icon(ui->live_dock_icon);
}

void macos_ui_shutdown(void) {
    NSApp.dockTile.contentView = nil;
    NSApp.dockTile.badgeLabel = nil;
    [NSApp.dockTile display];
    gDockTileView = nil;
    NSApp.servicesProvider = nil;
    gServicesProvider = nil;
    macos_ui_set_global_hotkeys(false);
    if (gHotKeyHandler) {
        RemoveEventHandler(gHotKeyHandler);
        gHotKeyHandler = NULL;
    }
    stopOptionKeyMonitors();
    if (gSysObserver) {
        [gSysObserver stop];
        gSysObserver = nil;
    }
    if (gStatusItem) {
        [[NSStatusBar systemStatusBar] removeStatusItem:gStatusItem];
        gStatusItem = nil;
    }
}

bool macos_ui_is_native_app(void) {
    return isAppBundle() ? true : false;
}
