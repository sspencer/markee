// Native macOS menus for Markee: Settings… (Cmd-,), View, Controls and Help.
// The Settings window edits config.ini in place; like System Settings, each change is saved as soon
// as it is made and there is no OK button.
#import <Cocoa/Cocoa.h>

#include "ini.h"
#include "renderer.h"
#include "macos_ui.h"

typedef NSString *_Nullable (^MarkeeValueBlock)(void);

static MarkeeMacUI gUI;
static NSString *gConfigPath;

// Indexed by MarkeePixelShape / MarkeeCaseTheme.
static NSArray<NSString *> *shapeTitles(void) {
    return @[@"Square LEDs", @"Round LEDs", @"SMD chips", @"Marquee bulbs", @"Monochrome LCD",
             @"Vacuum fluorescent", @"Incandescent", @"Gas plasma", @"Colour CRT", @"Flip-dot"];
}
static NSArray<NSString *> *caseTitles(void) {
    return @[@"White", @"Charcoal", @"Orange", @"Retro beige"];
}

static NSString *trimmed(NSString *s) {
    return [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
}

static unsigned clampByte(CGFloat v) {
    long n = lround(v * 255.0);
    return (unsigned)(n < 0 ? 0 : (n > 255 ? 255 : n));
}

// GLFW's menu bar has no Edit menu, so route the standard editing shortcuts and Cmd-W here.
@interface MarkeeSettingsWindow : NSWindow
@end

@implementation MarkeeSettingsWindow
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    NSEventModifierFlags mods = event.modifierFlags & NSEventModifierFlagDeviceIndependentFlagsMask;
    NSString *key = event.charactersIgnoringModifiers.lowercaseString;
    if (mods == NSEventModifierFlagCommand) {
        if ([key isEqualToString:@"w"]) {
            [self performClose:nil];
            return YES;
        }
        NSDictionary<NSString *, NSString *> *edits = @{@"x": @"cut:", @"c": @"copy:", @"v": @"paste:",
                                                         @"a": @"selectAll:", @"z": @"undo:"};
        if (edits[key] && [NSApp sendAction:NSSelectorFromString(edits[key]) to:nil from:self]) return YES;
    } else if (mods == (NSEventModifierFlagCommand | NSEventModifierFlagShift) && [key isEqualToString:@"z"]) {
        if ([NSApp sendAction:@selector(redo:) to:nil from:self]) return YES;
    }
    return [super performKeyEquivalent:event];
}

- (void)cancelOperation:(id)sender {
    [self performClose:sender];
}
@end

@interface MarkeeSettingsController : NSObject <NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate>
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
    split.view.frame = NSMakeRect(0, 0, 700, 480);

    _window = [[MarkeeSettingsWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, 700, 480)
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                            NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView
                    backing:NSBackingStoreBuffered
                      defer:NO];
    _window.contentViewController = split;
    _window.toolbar = [NSToolbar new];  // empty unified toolbar gives the System Settings title bar
    _window.toolbarStyle = NSWindowToolbarStyleUnified;
    _window.releasedWhenClosed = NO;
    _window.delegate = self;
    [_window setContentSize:NSMakeSize(700, 480)];
    [_window center];
}

- (void)syncWindowLevel {
    // Stay above the display window when it floats (always_on_top).
    NSWindowLevel level = NSNormalWindowLevel;
    for (NSWindow *w in NSApp.windows) {
        if (w != _window && w.isVisible) level = MAX(level, w.level);
    }
    _window.level = level;
}

- (void)show:(id)sender {
    (void)sender;
    if (!_window) [self buildWindow];
    [self reload];
    [self syncWindowLevel];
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
    if ([key isEqualToString:@"always_on_top"]) [self syncWindowLevel];
    return YES;
}

#pragma mark - Controls

- (NSTextField *)label:(NSString *)text {
    return [NSTextField labelWithString:text];
}

- (NSTextField *)note:(NSString *)text {
    NSTextField *n = [NSTextField wrappingLabelWithString:text];
    n.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    n.textColor = NSColor.secondaryLabelColor;
    n.preferredMaxLayoutWidth = 300;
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
    grid.rowSpacing = 12;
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
            [grid rowAtIndex:i].topPadding = -6;  // a hint sits close under its control
        }
    }

    NSView *pane = [NSView new];
    NSTextField *foot = [self note:footnote];
    foot.preferredMaxLayoutWidth = 440;
    for (NSView *v in @[grid, foot]) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [pane addSubview:v];
    }
    [NSLayoutConstraint activateConstraints:@[
        [grid.topAnchor constraintEqualToAnchor:pane.topAnchor constant:24],
        [grid.centerXAnchor constraintEqualToAnchor:pane.centerXAnchor],
        [grid.leadingAnchor constraintGreaterThanOrEqualToAnchor:pane.leadingAnchor constant:24],
        [foot.topAnchor constraintGreaterThanOrEqualToAnchor:grid.bottomAnchor constant:20],
        [foot.leadingAnchor constraintEqualToAnchor:pane.leadingAnchor constant:28],
        [foot.trailingAnchor constraintLessThanOrEqualToAnchor:pane.trailingAnchor constant:-28],
        [foot.bottomAnchor constraintEqualToAnchor:pane.bottomAnchor constant:-20],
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
    NSColorWell *well;
    if (@available(macOS 13.0, *)) {
        well = [NSColorWell colorWellWithStyle:NSColorWellStyleMinimal];
    } else {
        well = [NSColorWell new];
    }
    well.color = [NSColor colorWithSRGBRed:_cfg.mono_color.r / 255.0 green:_cfg.mono_color.g / 255.0
                                      blue:_cfg.mono_color.b / 255.0 alpha:1];
    well.target = self;
    well.action = @selector(changed:);
    well.identifier = @"monochrome";
    __weak NSButton *wt = tint;
    __weak NSColorWell *wwell = well;
    [self track:@"monochrome" value:^NSString * {
        if (wt.state != NSControlStateValueOn) return @"off";
        NSColor *c = [wwell.color colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
        return [NSString stringWithFormat:@"#%02x%02x%02x", clampByte(c.redComponent),
                                          clampByte(c.greenComponent), clampByte(c.blueComponent)];
    }];

    return [self paneWithRows:@[
        @[[self label:@"Resolution:"], [self row:@[w, [self label:@"×"], h, [self label:@"LEDs"]]]],
        @[[self label:@"Zoom:"], [self row:@[[self field:@(_cfg.zoom) key:@"zoom" width:56 placeholder:nil
                                                  formatter:[self numberMin:MARKEE_MIN_ZOOM max:MARKEE_MAX_ZOOM digits:2]
                                                     secure:NO track:YES], [self label:@"×"]]]],
        @[[self label:@"Pixel style:"], [self popup:shapeTitles() values:shapeValues
                                           selected:@(renderer_pixel_shape_name(_cfg.pixel_shape)) key:@"shape"]],
        @[[self label:@"Monochrome:"], [self row:@[tint, well]]],
        @[[self label:@"DPI:"], [self field:@((int)_cfg.override_dpi) key:@"dpi" width:56 placeholder:nil
                                   formatter:[self numberMin:0 max:10000 digits:0] secure:NO track:YES]],
        @[NSGridCell.emptyContentView, [self note:@"0 detects the monitor's DPI automatically."]],
    ] footnote:@"Pixel style and monochrome apply immediately. Resolution, zoom and DPI apply the next time Markee starts."];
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

    return [self paneWithRows:@[
        @[[self label:@"Case:"], [self popup:caseTitles()
                                       values:@[@"white", @"charcoal", @"orange", @"retro"]
                                     selected:@(renderer_case_theme_name(_cfg.case_theme)) key:@"case"]],
        [self checkRow:[self check:@"Keep above other windows" key:@"always_on_top" on:_cfg.always_on_top]],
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
    ] footnote:@"Case, Keep above other windows and Remember window position apply immediately. "
               @"The rest apply the next time Markee starts."];
}

- (NSView *)serverPane {
    return [self paneWithRows:@[
        @[[self label:@"Host:"], [self field:_cfg.host_set ? @(_cfg.host) : nil key:@"host" width:220
                                  placeholder:@MARKEE_DEFAULT_HOST formatter:nil secure:NO track:YES]],
        @[[self label:@"Port:"], [self field:@(_cfg.port) key:@"port" width:70 placeholder:nil
                                  formatter:[self numberMin:0 max:65535 digits:0] secure:NO track:YES]],
        @[NSGridCell.emptyContentView, [self note:@"0 picks a free port."]],
        @[[self label:@"Token:"], [self field:@(_cfg.token) key:@"token" width:220
                                   placeholder:@"None (no authentication)" formatter:nil secure:YES track:YES]],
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
    return [self paneWithRows:@[
        @[[self label:@"At startup:"], [self check:@"Play the demo animation" key:@"demo" on:_cfg.start_demo]],
        [self checkRow:[self check:@"Mute alert sounds" key:@"mute" on:_cfg.mute]],
    ] footnote:@"These apply the next time Markee starts."];
}
@end

#pragma mark - View, Controls and Help menus

@interface MarkeeMenuController : NSObject <NSMenuItemValidation>
@property(nonatomic, strong) NSWindow *helpWindow;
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
        item.action == @selector(revealConfig:)) {
        return gConfigPath.length > 0;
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
        case MARKEE_CMD_DEMO: on = s.demo; break;
        case MARKEE_CMD_RECORD: item.title = s.recording ? @"Stop Recording" : @"Start Recording"; break;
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
        // Nothing saved yet: create an empty file (0600, matching markee_config_set_key) so the editor can open it.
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
        "<p>These work while the display window is active, and are also in the View and Controls menus.</p>"
        "<table>"
        "<tr><td><b>P</b></td><td>Next pixel style</td></tr>"
        "<tr><td><b>K</b></td><td>Next case color</td></tr>"
        "<tr><td><b>M</b></td><td>Monochrome on or off</td></tr>"
        "<tr><td><b>T</b></td><td>Keep on top</td></tr>"
        "<tr><td><b>+</b> / <b>&minus;</b></td><td>Brighter / dimmer</td></tr>"
        "<tr><td><b>D</b></td><td>Demo animation on or off</td></tr>"
        "<tr><td><b>C</b></td><td>Clear the display</td></tr>"
        "<tr><td><b>1</b> <b>2</b> <b>3</b></td><td>Play the ding, chime and bell sounds</td></tr>"
        "<tr><td><b>R</b></td><td>Start or stop recording <code>recording.gif</code></td></tr>"
        "<tr><td><b>F12</b></td><td>Save <code>snapshot.png</code></td></tr>"
        "<tr><td><b>Space</b></td><td>Send an <code>action</code> button event to <code>/events</code></td></tr>"
        "<tr><td><b>&#8984;S</b></td><td>Save the current look as the default</td></tr>"
        "<tr><td><b>&#8984;,</b></td><td>Settings</td></tr>"
        "</table>"
        "<p>Changes made with these keys last until Markee quits. Choose View &gt; Save Display as Default "
        "to keep the pixel style, case color, monochrome and keep-on-top settings. Recordings and snapshots "
        "are saved in the working folder (your Desktop when Markee is opened from Finder).</p>"

        "<h2>Pixel styles</h2><p>%@.</p>"

        "<h2>Settings</h2>"
        "<p>Markee &gt; Settings&hellip; edits the config file:<br><code>%@</code><br>"
        "Pixel style, monochrome, case color, keep on top and remember position apply at once; the rest "
        "apply the next time Markee starts. Command-line options override the file.</p>"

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
    NSWindowLevel level = NSNormalWindowLevel;
    for (NSWindow *w in NSApp.windows) {
        if (w != self.helpWindow && w.isVisible) level = MAX(level, w.level);
    }
    self.helpWindow.level = level;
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
    [self add:menu title:nextTitle cmd:cmd arg:-1 key:key];
    [menu addItem:NSMenuItem.separatorItem];
    for (NSUInteger i = 0; i < titles.count; i++) [self add:menu title:titles[i] cmd:cmd arg:(int)i key:nil];
    return menu;
}

- (NSMenu *)viewMenu {
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"View"];
    [m addItemWithTitle:@"Pixel Style" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Pixel Style" titles:shapeTitles() cmd:MARKEE_CMD_SHAPE nextKey:@"p" nextTitle:@"Next Pixel Style"];
    [m addItemWithTitle:@"Case Color" action:NULL keyEquivalent:@""].submenu =
        [self choiceMenu:@"Case Color" titles:caseTitles() cmd:MARKEE_CMD_CASE nextKey:@"k" nextTitle:@"Next Case Color"];
    [self add:m title:@"Monochrome" cmd:MARKEE_CMD_MONO arg:0 key:@"m"];
    [self add:m title:@"Keep on Top" cmd:MARKEE_CMD_ON_TOP arg:0 key:@"t"];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Brighter" cmd:MARKEE_CMD_BRIGHTER arg:0 key:@"+"];
    [self add:m title:@"Dimmer" cmd:MARKEE_CMD_DIMMER arg:0 key:@"-"];
    [m addItem:NSMenuItem.separatorItem];
    [self add:m title:@"Demo Animation" cmd:MARKEE_CMD_DEMO arg:0 key:@"d"];
    [m addItem:NSMenuItem.separatorItem];
    NSMenuItem *save = [m addItemWithTitle:@"Save Display as Default" action:@selector(saveDefaults:) keyEquivalent:@"s"];
    save.target = self;
    save.toolTip = @"Write the pixel style, case color, monochrome and keep-on-top settings to config.ini.";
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
    [self add:m title:@"Start Recording" cmd:MARKEE_CMD_RECORD arg:0 key:@"r"];
    [self add:m title:@"Save Snapshot" cmd:MARKEE_CMD_SNAPSHOT arg:0
              key:[NSString stringWithFormat:@"%C", (unichar)NSF12FunctionKey]];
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
@end

static MarkeeSettingsController *gController;
static MarkeeMenuController *gMenus;
static NSMutableArray<NSString *> *gPendingURLs;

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

static NSMenuItem *topMenu(NSMenu *menu) {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:menu.title action:NULL keyEquivalent:@""];
    item.submenu = menu;
    return item;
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

    if (gConfigPath.length) {
        gController = [MarkeeSettingsController new];
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"Settings…" action:@selector(show:) keyEquivalent:@","];
        item.target = gController;
        // GLFW's app menu starts "About Markee", separator; Settings goes right after, as in every Mac app.
        NSInteger at = appMenu.numberOfItems >= 2 ? 2 : appMenu.numberOfItems;
        [appMenu insertItem:item atIndex:at];
        [appMenu insertItem:NSMenuItem.separatorItem atIndex:at + 1];
    }

    // Mac order: App, View, Controls, Window, Help.
    NSInteger windowAt = [bar indexOfItemWithSubmenu:NSApp.windowsMenu];
    if (windowAt < 0) windowAt = bar.numberOfItems;
    [bar insertItem:topMenu([gMenus viewMenu]) atIndex:windowAt];
    [bar insertItem:topMenu([gMenus controlsMenu]) atIndex:windowAt + 1];
    NSMenu *help = [gMenus helpMenu];
    [bar addItem:topMenu(help)];
    NSApp.helpMenu = help;
}

bool macos_ui_is_native_app(void) {
    // Launched from Finder/Dock through Markee.app (not from a shell, not LSUIElement).
    NSBundle *b = NSBundle.mainBundle;
    return b.bundleIdentifier != nil &&
           [b.bundlePath.pathExtension isEqualToString:@"app"] &&
           NSApp.activationPolicy == NSApplicationActivationPolicyRegular;
}
