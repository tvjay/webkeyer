// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
#import <Cocoa/Cocoa.h>

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <mutex>

#include "include/cef_app.h"
#include "include/cef_application_mac.h"
#include "mac_app.h"

// CEF needs an NSApplication that tracks whether it is inside -sendEvent:.
@interface WkApplication : NSApplication <CefAppProtocol> {
 @private
  BOOL handlingSendEvent_;
}
@end

@implementation WkApplication
- (BOOL)isHandlingSendEvent { return handlingSendEvent_; }
- (void)setHandlingSendEvent:(BOOL)handlingSendEvent { handlingSendEvent_ = handlingSendEvent; }
- (void)sendEvent:(NSEvent*)event {
  CefScopedSendingEvent sendingEventScoper;
  [super sendEvent:event];
}
// Quit (Cmd-Q, the Dock menu, the menu bar menu): the same orderly shutdown as SIGTERM, which stops the
// outputs and closes the browsers before Chromium exits.
- (void)terminate:(id)sender { kill(getpid(), SIGTERM); }
@end

static std::atomic<int> gPort{8400};
static std::mutex gStatusMu;
static std::function<std::string()> gStatus;

static void openPage(NSString* path) {
  NSURL* url = [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%d/%@", gPort.load(), path]];
  [[NSWorkspace sharedWorkspace] openURL:url];
}

@interface WkDelegate : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSMenuItem* statusLine;
@end

@implementation WkDelegate
- (void)openControl:(id)sender { openPage(@""); }
- (void)openSettings:(id)sender { openPage(@"settings.html"); }
// A click on the Dock icon opens the control page (the app has no window of its own).
- (BOOL)applicationShouldHandleReopen:(NSApplication*)app hasVisibleWindows:(BOOL)flag {
  openPage(@"");
  return NO;
}
- (NSMenu*)applicationDockMenu:(NSApplication*)app {
  NSMenu* m = [[NSMenu alloc] init];
  [m addItemWithTitle:@"Open Control Page" action:@selector(openControl:) keyEquivalent:@""].target = self;
  [m addItemWithTitle:@"Open Output Settings" action:@selector(openSettings:) keyEquivalent:@""].target = self;
  return m;
}
// The menu bar menu shows what is running, read when it opens.
- (void)menuNeedsUpdate:(NSMenu*)menu {
  std::string line;
  {
    std::lock_guard<std::mutex> l(gStatusMu);
    if (gStatus) line = gStatus();
  }
  NSString* t = line.empty() ? [NSString stringWithFormat:@"Control page: port %d", gPort.load()]
                             : [NSString stringWithUTF8String:line.c_str()];
  self.statusLine.title = t;
}
@end

static WkDelegate* gDelegate;
static NSStatusItem* gStatusItem;

static NSMenu* makeAppMenu(WkDelegate* d) {
  NSMenu* bar = [[NSMenu alloc] init];
  NSMenuItem* appItem = [[NSMenuItem alloc] init];
  [bar addItem:appItem];
  NSMenu* app = [[NSMenu alloc] initWithTitle:@"WebKeyer"];
  [app addItemWithTitle:@"Open Control Page" action:@selector(openControl:) keyEquivalent:@"o"].target = d;
  [app addItemWithTitle:@"Open Output Settings" action:@selector(openSettings:) keyEquivalent:@","].target = d;
  [app addItem:[NSMenuItem separatorItem]];
  [app addItemWithTitle:@"Hide WebKeyer" action:@selector(hide:) keyEquivalent:@"h"];
  [app addItem:[NSMenuItem separatorItem]];
  [app addItemWithTitle:@"Quit WebKeyer" action:@selector(terminate:) keyEquivalent:@"q"];
  appItem.submenu = app;
  return bar;
}

void wkMacCreateApplication() {
  @autoreleasepool {
    [WkApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];  // Dock icon
    gDelegate = [[WkDelegate alloc] init];
    NSApp.delegate = gDelegate;
    NSApp.mainMenu = makeAppMenu(gDelegate);

    // Menu bar item: shows that WebKeyer is running, with a few commands.
    gStatusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSImage* img = [NSImage imageWithSystemSymbolName:@"rectangle.on.rectangle" accessibilityDescription:@"WebKeyer"];
    if (img) {
      [img setTemplate:YES];
      gStatusItem.button.image = img;
    } else {
      gStatusItem.button.title = @"WK";
    }
    gStatusItem.button.toolTip = @"WebKeyer";
    NSMenu* m = [[NSMenu alloc] init];
    m.delegate = gDelegate;
    gDelegate.statusLine = [m addItemWithTitle:@"WebKeyer is running" action:nil keyEquivalent:@""];
    gDelegate.statusLine.enabled = NO;
    [m addItem:[NSMenuItem separatorItem]];
    [m addItemWithTitle:@"Open Control Page" action:@selector(openControl:) keyEquivalent:@""].target = gDelegate;
    [m addItemWithTitle:@"Open Output Settings" action:@selector(openSettings:) keyEquivalent:@""].target = gDelegate;
    [m addItem:[NSMenuItem separatorItem]];
    [m addItemWithTitle:@"Quit WebKeyer" action:@selector(terminate:) keyEquivalent:@""];
    gStatusItem.menu = m;
  }
}

void wkMacSetPort(int port) { gPort = port; }

void wkMacSetStatusProvider(std::function<std::string()> fn) {
  std::lock_guard<std::mutex> l(gStatusMu);
  gStatus = std::move(fn);
}

void wkMacRunLoop() { CefRunMessageLoop(); }
