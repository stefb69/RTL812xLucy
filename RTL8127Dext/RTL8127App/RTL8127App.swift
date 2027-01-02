// SPDX-License-Identifier: GPL-2.0-only
//
// RTL8127App.swift -- host app for the RTL8127 DriverKit extension.
//
// DriverKit extensions can only be activated from an app that embeds them
// (Contents/Library/SystemExtensions). This app does the whole job for the
// user: it installs the extension, opens the right System
// Settings pane when macOS asks for approval, and then shows whether a
// Realtek card is present, whether the driver is attached to it, and the
// state of the network link.

import SwiftUI
import SystemExtensions
import SystemConfiguration
import IOKit
import AppKit
import ServiceManagement
import UserNotifications

// MARK: - Extension state

enum DriverState: Equatable {
    case wrongLocation
    case checking
    case installing
    case removing
    case waitingForApproval
    case enabled
    case rebootRequired
    case failed(String)
    case notInstalled
}

/// What the user decided on a macOS that has Apple's Realtek driver.
enum DriverMode: String {
    case system   // leave the card to macOS (default on a fresh install)
    case ours     // use this driver (jumbo frames; replug after each boot)

    init?(rawValue: String) {
        switch rawValue {
        case "system": self = .system
        case "ours", "jumbo": self = .ours   // "jumbo" was the 0.2.28 name
        default: return nil
        }
    }
}

struct DriverVersion: Equatable {
    let release: String
    let build: String

    var displayName: String {
        release.isEmpty || release == build ? build : "\(release) (\(build))"
    }
}

struct DriverUpdate: Equatable {
    let enabled: DriverVersion
    let bundled: DriverVersion

    init?(enabledVersions: [DriverVersion], bundled: DriverVersion) {
        // Multiple enabled records can occur during a transition. Wait until
        // macOS reports a single version before describing it as current.
        guard enabledVersions.count == 1, let enabled = enabledVersions.first,
              enabled != bundled else { return nil }
        self.enabled = enabled
        self.bundled = bundled
    }
}

// MARK: - Application lifecycle

@main
@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate, NSMenuDelegate {
    private let manager = DriverManager()
    private var mainWindow: NSWindow?
    private var mainWindowOpen = false
    private var settingsWindow: NSWindow?
    private var statusItem: NSStatusItem?
    private var loginChecksPending = false
    private var updatePanel: NSPanel?
    private var displayedDriverUpdate: DriverUpdate?
    private var offeredUpdate = false

    static func main() {
        let app = NSApplication.shared
        let delegate = AppDelegate()
        app.delegate = delegate
        app.setActivationPolicy(delegate.manager.menuBarMode ? .accessory : .regular)
        withExtendedLifetime(delegate) { app.run() }
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        let event = NSAppleEventManager.shared().currentAppleEvent
        let atLogin = event?.eventID == kAEOpenApplication &&
            event?.paramDescriptor(forKeyword: keyAEPropData)?.enumCodeValue == keyAELaunchedAsLogInItem

        configureMainMenu()
        updatePresentation()
        manager.onDriverUpdate = { [weak self] update in
            self?.offerDriverUpdate(update)
        }
        if atLogin {
            runLoginChecks()
        } else {
            showMainWindow()
        }
    }

    func applicationDidBecomeActive(_ notification: Notification) {
        if mainWindowOpen || settingsWindow != nil { manager.refreshLaunchAtLogin() }
        if mainWindowOpen { manager.refreshDriverApproval() }
    }

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows: Bool) -> Bool {
        showMainWindow()
        return false
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        !manager.menuBarMode && !loginChecksPending && settingsWindow == nil && updatePanel == nil
    }

    func windowWillClose(_ notification: Notification) {
        guard let window = notification.object as? NSWindow else { return }
        if window === updatePanel {
            updatePanel = nil
            displayedDriverUpdate = nil
            quitIfIdle()
        } else if window === settingsWindow {
            settingsWindow = nil
            quitIfIdle()
        } else if window === mainWindow {
            mainWindowOpen = false
            manager.stopMonitoring()
            updatePresentation()
        }
    }

    private func runLoginChecks() {
        loginChecksPending = true
        let checks = DispatchGroup()
        checks.enter()
        manager.checkAtLogin { checks.leave() }
        checks.enter()
        manager.checkForDriverUpdateAtLogin { checks.leave() }
        checks.notify(queue: .main) { [weak self] in
            guard let self else { return }
            self.loginChecksPending = false
            if let update = self.manager.availableDriverUpdate { self.offerDriverUpdate(update) }
            self.quitIfIdle()
        }
    }

    private func quitIfIdle() {
        if !loginChecksPending && !manager.menuBarMode && !mainWindowOpen && settingsWindow == nil && updatePanel == nil {
            NSApp.terminate(nil)
        }
    }

    private func offerDriverUpdate(_ update: DriverUpdate) {
        guard manager.showDriverUpdatePanelAtStartup && !offeredUpdate else { return }
        offeredUpdate = true
        showDriverUpdate(update)
    }

    private func showDriverUpdate(_ update: DriverUpdate) {
        if let updatePanel, displayedDriverUpdate == update {
            updatePanel.makeKeyAndOrderFront(nil)
            NSApp.activate()
            return
        }
        updatePanel?.close()
        let panel = NSPanel(contentRect: .zero, styleMask: [.titled, .closable], backing: .buffered, defer: false)
        panel.title = "RTL8127App"
        panel.isReleasedWhenClosed = false
        panel.isFloatingPanel = true
        panel.hidesOnDeactivate = false
        let view = DriverUpdateView(update: update, later: { [weak panel] in
            panel?.close()
        }, install: { [weak self, weak panel] in
            guard let self else { return }
            self.presentMainWindow()
            self.manager.installDriverUpdate(update)
            panel?.close()
        })
        let controller = NSHostingController(rootView: view)
        panel.contentViewController = controller
        panel.setContentSize(controller.view.fittingSize)
        panel.center()
        panel.delegate = self
        updatePanel = panel
        displayedDriverUpdate = update
        NSApp.activate()
        panel.makeKeyAndOrderFront(nil)
    }

    @objc private func showMainWindow() {
        presentMainWindow()
        manager.startInteractiveSession()
    }

    private func presentMainWindow() {
        if mainWindow == nil {
            let view = ContentView(manager: manager, reviewDriverUpdate: { [weak self] update in
                self?.showDriverUpdate(update)
            })
            let window = NSWindow(contentViewController: NSHostingController(rootView: view))
            window.title = String(localized: "RTL8127 10GbE Driver")
            window.styleMask = [.titled, .closable, .miniaturizable, .resizable]
            window.isReleasedWhenClosed = false
            window.contentMinSize = NSSize(width: 660, height: 390)
            window.setContentSize(NSSize(width: 720, height: 480))
            window.center()
            window.setFrameAutosaveName("RTL8127MainWindow")
            window.delegate = self
            mainWindow = window
        }

        mainWindowOpen = true
        updatePresentation()
        manager.startMonitoring()
        mainWindow?.makeKeyAndOrderFront(nil)
        NSApp.activate()
    }

    @objc private func showSettings() {
        if settingsWindow == nil {
            let view = AppSettingsView(manager: manager, setMenuBarMode: { [weak self] enabled in
                guard let self else { return }
                self.manager.menuBarMode = enabled
                self.updatePresentation()
            })
            let controller = NSHostingController(rootView: view)
            let window = NSWindow(contentViewController: controller)
            window.title = String(localized: "Settings")
            window.styleMask = [.titled, .closable]
            window.isReleasedWhenClosed = false
            window.setContentSize(controller.view.fittingSize)
            window.center()
            window.delegate = self
            settingsWindow = window
        }
        manager.refreshLaunchAtLogin()
        NSApp.activate()
        settingsWindow?.makeKeyAndOrderFront(nil)
    }

    private func updatePresentation() {
        NSApp.setActivationPolicy(manager.menuBarMode && !mainWindowOpen ? .accessory : .regular)
        if manager.menuBarMode {
            guard statusItem == nil else { return }
            let item = NSStatusBar.system.statusItem(withLength: NSStatusItem.variableLength)
            let icon = NSImage(named: "MenuBarIcon")
            icon?.isTemplate = true
            item.button?.image = icon
            item.button?.setAccessibilityLabel("RTL8127App")
            let menu = makeAppMenu()
            menu.delegate = self
            item.menu = menu
            statusItem = item
        } else if let statusItem {
            NSStatusBar.system.removeStatusItem(statusItem)
            self.statusItem = nil
        }
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        // Refresh the snapshot even when the main window is closed.
        let cards = Hardware.scan()
        menu.removeAllItems()
        for card in cards {
            addInterface(card, to: menu)
            menu.addItem(.separator())
        }
        addAppMenuItems(to: menu)
    }

    private func addInterface(_ card: CardInfo, to menu: NSMenu) {
        let name = card.displayName
        let heading = menu.addItem(withTitle: name == card.model ? name : "\(name) - \(card.model)",
                                   action: #selector(showInterface(_:)), keyEquivalent: "")
        heading.target = self
        heading.representedObject = card.id

        let font = NSFont.menuFont(ofSize: 0)
        let title = NSMutableAttributedString(string: heading.title, attributes: [.font: font])
        title.addAttribute(.font, value: NSFontManager.shared.convert(font, toHaveTrait: .boldFontMask),
                           range: NSRange(location: 0, length: name.utf16.count))
        heading.attributedTitle = title

        let driver = card.driver ?? String(localized: "No driver attached")
        addInterfaceDetail(driver, color: .labelColor, to: menu)

        let link: String
        switch card.linkUp {
        case true?:  link = String(localized: "Link up")
        case false?: link = String(localized: "No link")
        case nil:    link = String(localized: "Link status unavailable")
        }
        let speed = card.linkUp == true ? card.speedMbps.map(linkSpeedText) : nil
        addInterfaceDetail(speed.map { "\(link) - \($0)" } ?? link, color: .secondaryLabelColor, to: menu)
    }

    private func addInterfaceDetail(_ text: String, color: NSColor, to menu: NSMenu) {
        let label = NSTextField(labelWithString: text)
        label.font = NSFont.menuFont(ofSize: NSFont.smallSystemFontSize)
        label.textColor = color
        label.sizeToFit()
        label.setFrameOrigin(NSPoint(x: 26, y: 1))

        let view = NSView(frame: NSRect(x: 0, y: 0, width: label.frame.maxX + 12, height: label.frame.height + 2))
        view.addSubview(label)

        let item = NSMenuItem(title: text, action: nil, keyEquivalent: "")
        item.view = view
        menu.addItem(item)
    }

    @objc private func showInterface(_ item: NSMenuItem) {
        guard let id = item.representedObject as? String else { return }
        manager.selectedCardID = id
        showMainWindow()
    }

    private func makeAppMenu() -> NSMenu {
        let menu = NSMenu(title: "RTL8127App")
        addAppMenuItems(to: menu)
        return menu
    }

    private func addAppMenuItems(to menu: NSMenu) {
        let show = menu.addItem(withTitle: String(localized: "Show RTL8127App"),
                                action: #selector(showMainWindow), keyEquivalent: "0")
        show.target = self
        let settings = menu.addItem(withTitle: String(localized: "Settings…"),
                                    action: #selector(showSettings), keyEquivalent: ",")
        settings.target = self
        menu.addItem(.separator())
        let quit = menu.addItem(withTitle: String(localized: "Quit RTL8127App"),
                                action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q")
        quit.target = NSApp
    }

    private func configureMainMenu() {
        let mainMenu = NSMenu()
        let appMenu = makeAppMenu()
        let about = NSMenuItem(title: String(localized: "About RTL8127App"),
                               action: #selector(NSApplication.orderFrontStandardAboutPanel(_:)),
                               keyEquivalent: "")
        about.target = NSApp
        appMenu.insertItem(about, at: 0)
        appMenu.insertItem(.separator(), at: 1)
        let appItem = NSMenuItem()
        appItem.submenu = appMenu
        mainMenu.addItem(appItem)

        let editItem = NSMenuItem()
        let editMenu = NSMenu(title: String(localized: "Edit"))
        editMenu.addItem(withTitle: String(localized: "Copy"),
                         action: #selector(NSText.copy(_:)), keyEquivalent: "c")
        editMenu.addItem(withTitle: String(localized: "Select All"),
                         action: #selector(NSText.selectAll(_:)), keyEquivalent: "a")
        editItem.submenu = editMenu
        mainMenu.addItem(editItem)

        let windowItem = NSMenuItem()
        let windowMenu = NSMenu(title: String(localized: "Window"))
        windowMenu.addItem(withTitle: String(localized: "Close"),
                           action: #selector(NSWindow.performClose(_:)), keyEquivalent: "w")
        windowMenu.addItem(withTitle: String(localized: "Minimize"),
                           action: #selector(NSWindow.performMiniaturize(_:)), keyEquivalent: "m")
        windowItem.submenu = windowMenu
        mainMenu.addItem(windowItem)
        NSApp.mainMenu = mainMenu
        NSApp.windowsMenu = windowMenu
    }
}

// MARK: - Hardware state (from the IORegistry)

struct NetworkService: Equatable {
    let id: String
    let name: String
}

struct CardInfo: Identifiable, Equatable {
    let id: String          // PCI registry path, qualified by vendor and device ID
    var model: String
    let vendorID: UInt16
    let deviceID: UInt16
    let pciAddress: String?
    let pciPath: String?
    let registryPath: String
    let namedPCIPath: String?
    var location: String      // "Thunderbolt" or "PCIe"
    var driver: String?       // kernel-side driver class attached to the device
    var interface: String?    // en10
    var linkUp: Bool?
    var speedMbps: Int?
    var mtu: Int?
    var linkOptions: [String]?
    var macAddress: String?
    var ipv4: String?
    var networkService: NetworkService?

    var displayName: String {
        guard let interface else { return model }
        return "\(networkService?.name ?? model) (\(interface))"
    }

    var loginID: String {
        networkService.map { "service:\($0.id)" } ?? id
    }

    mutating func updateLink(status: Int, speedBitsPerSecond: Int?) {
        // A later registry node can report a new state without a speed.
        guard status & 0x1 != 0 else { return }
        let up = status & 0x2 != 0
        linkUp = up
        let mbps = (speedBitsPerSecond ?? 0) / 1_000_000
        speedMbps = up && mbps > 0 ? mbps : nil
    }

    /// Attached to this project's DriverKit extension.
    var usesOurDriver: Bool { driver == "RTL8127Driver" }
    /// Attached to a driver shipped by Apple (macOS 27+: AppleEthernetRL).
    var usesAppleDriver: Bool { driver?.hasPrefix("AppleEthernet") == true }

    // AppleEthernetRL advertises IOPCIMatch 0x812410ec&0xfffcffff.
    var matchesAppleDriver: Bool { vendorID == 0x10ec && (0x8124...0x8127).contains(deviceID) }
}

private func linkSpeedText(_ mbps: Int) -> String {
    guard mbps >= 1000 else { return String(localized: "\(mbps) Mbit/s") }
    let gbps = (Double(mbps) / 1000).formatted(.number.precision(.fractionLength(0...3)))
    return String(localized: "\(gbps) Gbit/s")
}

enum Hardware {
    // macOS can redact AF_LINK addresses for unprivileged callers.
    private static let redactedMAC = "02:00:00:00:00:00"

    static let models: [UInt16: String] = [
        0x8127: "RTL8127 (10GBASE-T)",
        0x0e10: "RTL8127ATF (10GBASE-SFI)",
        0x8126: "RTL8126 (5GbE)",
        0x5000: "RTL8126 (5GbE)",
        0x8125: "RTL8125 (2.5GbE)",
        0x8162: "RTL8162 (1GbE)",
        0x3000: "RTL8125 (2.5GbE)",
    ]

    static func property(_ entry: io_registry_entry_t, _ key: String) -> Any? {
        IORegistryEntryCreateCFProperty(entry, key as CFString, kCFAllocatorDefault, 0)?
            .takeRetainedValue()
    }

    static func u16(_ entry: io_registry_entry_t, _ key: String) -> UInt16? {
        guard let d = property(entry, key) as? Data, d.count >= 2 else { return nil }
        return UInt16(d[d.startIndex]) | UInt16(d[d.startIndex + 1]) << 8
    }

    static func scan() -> [CardInfo] {
        var iterator: io_iterator_t = 0
        guard IOServiceGetMatchingServices(kIOMainPortDefault,
                                           IOServiceMatching("IOPCIDevice"),
                                           &iterator) == KERN_SUCCESS else { return [] }
        defer { IOObjectRelease(iterator) }

        let services = networkServices()
        var hardwareAddresses: [String: String]?
        var cards: [CardInfo] = []
        while true {
            let dev = IOIteratorNext(iterator)
            if dev == 0 { break }
            defer { IOObjectRelease(dev) }
            guard let vendor = u16(dev, "vendor-id"),
                  let devID = u16(dev, "device-id"),
                  vendor == 0x10ec || (vendor == 0x1186 && devID == 0x8125),
                  let model = models[devID] else { continue }

            guard let path = IORegistryEntryCopyPath(dev, kIOServicePlane) else { continue }
            let location = path.takeRetainedValue() as String
            let pciAddress = pciLocation(of: dev).map {
                String(format: "%02x:%02x.%x", Int($0.bus), Int($0.device), Int($0.function))
            }
            let paths = pciPaths(from: dev)
            var info = CardInfo(id: "pci:\(vendor):\(devID):\(location)",
                                model: model, vendorID: vendor, deviceID: devID,
                                pciAddress: pciAddress, pciPath: paths.uefi, registryPath: location,
                                namedPCIPath: paths.named, location: "PCIe")
            if property(dev, "IOPCITunnelled") as? Bool == true { info.location = "Thunderbolt" }
            walk(dev, into: &info)
            if let ifname = info.interface {
                let settings = linkSettings(of: ifname, needsSpeed: info.linkUp == true && info.speedMbps == nil)
                info.mtu = settings.mtu
                info.linkOptions = settings.options
                if let speed = settings.speedMbps { info.speedMbps = speed }
                (info.macAddress, info.ipv4) = addresses(of: ifname)
                if info.macAddress == nil {
                    if hardwareAddresses == nil { hardwareAddresses = hardwareMACAddresses() }
                    info.macAddress = hardwareAddresses?[ifname]
                }
                info.networkService = services[ifname]
            }
            cards.append(info)
        }
        return cards.sorted {
            let order = $0.displayName.localizedStandardCompare($1.displayName)
            return order == .orderedSame ? $0.id < $1.id : order == .orderedAscending
        }
    }

    private static func pciLocation(of entry: io_registry_entry_t) -> (bus: UInt8, device: UInt8, function: UInt8)? {
        guard let debug = property(entry, "pcidebug") as? String else { return nil }
        // Bridge entries can append a secondary/subordinate bus range in parentheses.
        let components = debug.prefix(while: { $0 != "(" }).split(separator: ":")
        guard components.count == 3,
              let bus = UInt8(components[0]),
              let device = UInt8(components[1]), device < 32,
              let function = UInt8(components[2]), function < 8 else { return nil }
        return (bus, device, function)
    }

    private static func pciPaths(from device: io_registry_entry_t) -> (uefi: String?, named: String?) {
        var uefiNodes: [String] = []
        var namedNodes: [String] = []
        var acpiRoot: String?
        var nodeCount = 0
        var entry = device
        IOObjectRetain(entry)
        defer { IOObjectRelease(entry) }

        while true {
            if IOObjectConformsTo(entry, "IOPCIDevice") != 0 {
                nodeCount += 1
                if let address = pciLocation(of: entry) {
                    uefiNodes.append(String(format: "Pci(0x%x,0x%x)", Int(address.device), Int(address.function)))
                }
                var location = [CChar](repeating: 0, count: MemoryLayout<io_name_t>.size)
                if let name = registryName(of: entry),
                   IORegistryEntryGetLocationInPlane(entry, kIOServicePlane, &location) == KERN_SUCCESS,
                   location[0] != 0 {
                    namedNodes.append("\(name)@\(String(cString: location).uppercased())")
                }
            } else if acpiRoot == nil, IOObjectConformsTo(entry, "IOACPIPlatformDevice") != 0,
                      let name = registryName(of: entry) {
                let uid = property(entry, "_UID")
                let number = (uid as? NSNumber)?.uint32Value ?? (uid as? String).flatMap { UInt32($0) } ?? 0
                acpiRoot = "/\(name)@\(number)/"
            }

            var parent: io_registry_entry_t = 0
            guard IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent) == KERN_SUCCESS else { break }
            IOObjectRelease(entry)
            entry = parent
        }

        let uefi = uefiNodes.count == nodeCount ? uefiNodes.reversed().joined(separator: "/") : nil
        let named = namedNodes.count == nodeCount ? (acpiRoot ?? "") + namedNodes.reversed().joined(separator: "/") : nil
        return (uefi, named)
    }

    private static func registryName(of entry: io_registry_entry_t) -> String? {
        var name = [CChar](repeating: 0, count: MemoryLayout<io_name_t>.size)
        guard IORegistryEntryGetName(entry, &name) == KERN_SUCCESS else { return nil }
        return String(cString: name)
    }

    private static func networkServices() -> [String: NetworkService] {
        guard let prefs = SCPreferencesCreate(nil, "RTL8127App" as CFString, nil),
              let set = SCNetworkSetCopyCurrent(prefs),
              let services = SCNetworkSetCopyServices(set) as? [SCNetworkService] else { return [:] }
        // Prefer enabled services if more than one name is assigned to a port.
        var result: [String: NetworkService] = [:]
        for service in services {
            guard let interface = SCNetworkServiceGetInterface(service),
                  let bsd = SCNetworkInterfaceGetBSDName(interface) as String?,
                  let id = SCNetworkServiceGetServiceID(service) as String?,
                  let name = SCNetworkServiceGetName(service) as String?,
                  result[bsd] == nil || SCNetworkServiceGetEnabled(service) else { continue }
            result[bsd] = NetworkService(id: id, name: name)
        }
        return result
    }

    /// Walk the device's children looking for the driver, the network
    /// interface and the link state.
    private static func walk(_ entry: io_registry_entry_t, into info: inout CardInfo) {
        var children: io_iterator_t = 0
        guard IORegistryEntryGetChildIterator(entry, kIOServicePlane, &children) == KERN_SUCCESS
        else { return }
        defer { IOObjectRelease(children) }

        while true {
            let child = IOIteratorNext(children)
            if child == 0 { break }
            defer { IOObjectRelease(child) }

            if info.driver == nil {
                var name = [CChar](repeating: 0, count: 128)
                IOObjectGetClass(child, &name)
                let className = String(cString: name)
                if className.hasPrefix("AppleEthernet") ||
                    IOObjectConformsTo(child, "IONetworkController") != 0 ||
                    IOObjectConformsTo(child, "IOUserNetworkEthernet") != 0 {
                    info.driver = (property(child, "IOUserClass") as? String) ?? className
                }
            }
            if let status = property(child, "IOLinkStatus") as? Int {
                let speed = property(child, "IOLinkSpeed") as? Int
                info.updateLink(status: status, speedBitsPerSecond: speed)
            }
            if let bsd = property(child, "BSD Name") as? String { info.interface = bsd }
            walk(child, into: &info)
        }
    }

    private static func hardwareMACAddresses() -> [String: String] {
        guard let interfaces = SCNetworkInterfaceCopyAll() as? [SCNetworkInterface] else { return [:] }
        var addresses: [String: String] = [:]
        for interface in interfaces {
            guard let bsdName = SCNetworkInterfaceGetBSDName(interface) as String?,
                  let mac = SCNetworkInterfaceGetHardwareAddressString(interface) as String?,
                  !mac.isEmpty, mac != redactedMAC else { continue }
            addresses[bsdName] = mac.lowercased()
        }
        return addresses
    }

    private static let linkOptionNames: [(mask: Int32, name: String)] = [
        (IFCAP_RXCSUM, "RXCSUM"), (IFCAP_TXCSUM, "TXCSUM"),
        (IFCAP_VLAN_MTU, "VLAN_MTU"), (IFCAP_VLAN_HWTAGGING, "VLAN_HWTAGGING"),
        (IFCAP_JUMBO_MTU, "JUMBO_MTU"), (IFCAP_TSO4, "TSO4"), (IFCAP_TSO6, "TSO6"),
        (IFCAP_LRO, "LRO"), (IFCAP_AV, "AV"), (IFCAP_TXSTATUS, "TXSTATUS"),
        (IFCAP_SKYWALK, "CHANNEL_IO"), (IFCAP_HW_TIMESTAMP, "HW_TIMESTAMP"),
        (IFCAP_SW_TIMESTAMP, "SW_TIMESTAMP"), (IFCAP_CSUM_PARTIAL, "PARTIAL_CSUM"),
        (IFCAP_CSUM_ZERO_INVERT, "ZEROINVERT_CSUM"),
        // Darwin's IFCAP_LRO_NUM_SEG bit is absent from the macOS 14 SDK.
        (0x08000, "LRO_NUM_SEG")
    ]

    // Swift cannot import the _IOWR expressions for interface requests.
    private static func interfaceIOCTL(_ number: UInt, size: Int) -> UInt {
        UInt(IOC_INOUT) | (UInt(size) << 16) | (UInt(UInt8(ascii: "i")) << 8) | number
    }

    private static func linkSettings(of ifname: String, needsSpeed: Bool)
        -> (mtu: Int?, options: [String]?, speedMbps: Int?) {
        guard ifname.utf8.count < Int(IFNAMSIZ) else { return (nil, nil, nil) }
        let fd = socket(AF_INET, SOCK_DGRAM, 0)
        guard fd >= 0 else { return (nil, nil, nil) }
        defer { close(fd) }

        var request = ifreq()
        _ = withUnsafeMutableBytes(of: &request.ifr_name) {
            strlcpy($0.baseAddress!.assumingMemoryBound(to: CChar.self), ifname, $0.count)
        }
        let speed = needsSpeed ? activeMediaSpeed(of: ifname, fd: fd) : nil
        let mtuRequest = interfaceIOCTL(51, size: MemoryLayout<ifreq>.size)  // SIOCGIFMTU
        let capRequest = interfaceIOCTL(91, size: MemoryLayout<ifreq>.size)  // SIOCGIFCAP
        let mtu = ioctl(fd, mtuRequest, &request) == 0 ? Int(request.ifr_ifru.ifru_mtu) : nil
        guard ioctl(fd, capRequest, &request) == 0 else { return (mtu, nil, speed) }

        // ifru_cap[1] contains enabled flags; ifru_cap[0] contains supported flags.
        let enabled = request.ifr_ifru.ifru_cap.1
        var options = linkOptionNames.filter { enabled & $0.mask != 0 }.map(\.name)
        let knownMask = linkOptionNames.reduce(Int32(0)) { $0 | $1.mask }
        let unknown = UInt32(bitPattern: enabled & ~knownMask)
        if unknown != 0 { options.append(String(format: "0x%X", unknown)) }
        return (mtu, options, speed)
    }

    private static func activeMediaSpeed(of ifname: String, fd: Int32) -> Int? {
        // IOSkywalkLegacyEthernet can publish a valid link with IOLinkSpeed == 0.
        var media = ifmediareq()
        _ = withUnsafeMutableBytes(of: &media.ifm_name) {
            strlcpy($0.baseAddress!.assumingMemoryBound(to: CChar.self), ifname, $0.count)
        }
        let request = interfaceIOCTL(72, size: MemoryLayout<ifmediareq>.size)  // SIOCGIFXMEDIA
        guard ioctl(fd, request, &media) == 0 else { return nil }
        return ethernetSpeed(status: media.ifm_status, active: media.ifm_active)
    }

    private static func ethernetSpeed(status: Int32, active: Int32) -> Int? {
        let linkFlags = IFM_AVALID | IFM_ACTIVE
        guard status & linkFlags == linkFlags, active & IFM_NMASK == IFM_ETHER else { return nil }

        // Swift cannot import IFM_X subtype constants. Decode the extended values
        // to the subtype numbers used in net/if_media.h.
        let subtype = (active & IFM_TMASK_COMPAT) | ((active & IFM_TMASK_EXT) >> IFM_TMASK_EXT_SHIFT)
        switch subtype {
        case IFM_10_T, IFM_10_STP, IFM_10_FL:
            return 10
        case IFM_100_TX, IFM_100_FX, IFM_100_T4, IFM_100_T2, 52:  // IFM_100_T
            return 100
        case IFM_1000_T, IFM_1000_SX, IFM_1000_LX, IFM_1000_CX, IFM_1000_KX, IFM_1000_CX_SGMII, 41:  // IFM_1000_SGMII
            return 1000
        case IFM_2500_T, 32, 36, 63:  // SX, KX, X
            return 2500
        case IFM_5000_T, 64, 69, 70:  // KR, KR-S, KR1
            return 5000
        case IFM_10G_T, IFM_10G_SR, IFM_10G_LR, IFM_10G_CX4, IFM_10G_KX4, IFM_10G_KR, IFM_10G_CR1, IFM_10G_ER,
             33, 34, 35, 42, 59:  // Twinax, Twinax Long, LRM, SFI, AOC
            return 10000
        default:
            return nil
        }
    }

    private static func addresses(of ifname: String) -> (mac: String?, ipv4: String?) {
        var list: UnsafeMutablePointer<ifaddrs>?
        guard getifaddrs(&list) == 0, let first = list else { return (nil, nil) }
        defer { freeifaddrs(list) }
        var mac: String?
        var ipv4: String?
        var next: UnsafeMutablePointer<ifaddrs>? = first
        while let entry = next, mac == nil || ipv4 == nil {
            defer { next = entry.pointee.ifa_next }
            guard String(cString: entry.pointee.ifa_name) == ifname,
                  let address = entry.pointee.ifa_addr else { continue }

            switch Int32(address.pointee.sa_family) {
            case AF_LINK where mac == nil:
                mac = macAddress(from: address)
            case AF_INET where ipv4 == nil:
                var host = [CChar](repeating: 0, count: Int(NI_MAXHOST))
                if getnameinfo(address, socklen_t(address.pointee.sa_len), &host, socklen_t(host.count),
                               nil, 0, NI_NUMERICHOST) == 0 {
                    ipv4 = String(cString: host)
                }
            default:
                break
            }
        }
        return (mac, ipv4)
    }

    private static func macAddress(from address: UnsafePointer<sockaddr>) -> String? {
        let length = Int(address.pointee.sa_len)
        guard let dataOffset = MemoryLayout<sockaddr_dl>.offset(of: \.sdl_data),
              let nameLengthOffset = MemoryLayout<sockaddr_dl>.offset(of: \.sdl_nlen),
              let addressLengthOffset = MemoryLayout<sockaddr_dl>.offset(of: \.sdl_alen),
              length >= dataOffset else { return nil }
        // sockaddr_dl stores the interface name immediately before its link address.
        let raw = UnsafeRawPointer(address)
        let offset = dataOffset + Int(raw.load(fromByteOffset: nameLengthOffset, as: UInt8.self))
        let size = Int(raw.load(fromByteOffset: addressLengthOffset, as: UInt8.self))
        guard size == 6, offset + size <= length else { return nil }
        let bytes = UnsafeRawBufferPointer(start: raw.advanced(by: offset), count: size)
        let mac = bytes.map { String(format: "%02x", Int($0)) }.joined(separator: ":")
        return mac == redactedMAC ? nil : mac
    }
}

// MARK: - Manager

// Keep read-only queries on a separate delegate from activation and removal.
private final class DriverPropertiesQuery: NSObject, OSSystemExtensionRequestDelegate {
    typealias Completion = (Result<[OSSystemExtensionProperties], Error>) -> Void
    private var requestInFlight: OSSystemExtensionRequest?
    private var callbacks: [Completion] = []

    func query(identifier: String, completion: @escaping Completion) {
        callbacks.append(completion)
        guard requestInFlight == nil else { return }
        let request = OSSystemExtensionRequest.propertiesRequest(forExtensionWithIdentifier: identifier, queue: .main)
        request.delegate = self
        requestInFlight = request
        OSSystemExtensionManager.shared.submitRequest(request)
        DispatchQueue.main.asyncAfter(deadline: .now() + 15) { [weak self, weak request] in
            guard let self, let request else { return }
            self.finish(request, with: .failure(URLError(.timedOut)))
        }
    }

    private func finish(_ request: OSSystemExtensionRequest, with result: Result<[OSSystemExtensionProperties], Error>) {
        guard request === requestInFlight else { return }
        let pending = callbacks
        callbacks.removeAll()
        requestInFlight = nil
        pending.forEach { $0(result) }
    }

    func request(_ request: OSSystemExtensionRequest, foundProperties properties: [OSSystemExtensionProperties]) {
        finish(request, with: .success(properties))
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        finish(request, with: .failure(error))
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {}
    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {}

    func request(_ request: OSSystemExtensionRequest, actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension replacement: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        .cancel
    }
}

final class DriverManager: NSObject, ObservableObject, OSSystemExtensionRequestDelegate {
    static let dextIdentifier = "net.wizzz.RTL8127Dext"
    static let settingsURL = URL(string:
        "x-apple.systempreferences:com.apple.LoginItems-Settings.extension"
        + "?extensionPointIdentifier=com.apple.system_extension.driver_extension")!

    @Published var state: DriverState = .checking
    @Published var cards: [CardInfo] = []
    @Published private(set) var availableDriverUpdate: DriverUpdate?
    @Published private(set) var isMovingToApplications = false
    @Published private(set) var moveToApplicationsError: String?
    var onDriverUpdate: ((DriverUpdate) -> Void)?
    private let propertiesQuery = DriverPropertiesQuery()

    @Published private(set) var launchAtLogin = (SMAppService.mainApp.status == .enabled)
    @Published var menuBarMode = UserDefaults.standard.bool(forKey: "menuBarMode") {
        didSet { UserDefaults.standard.set(menuBarMode, forKey: "menuBarMode") }
    }
    @Published var showDriverUpdatePanelAtStartup =
        UserDefaults.standard.object(forKey: "showDriverUpdatePanelAtStartup") as? Bool ?? true {
        didSet { UserDefaults.standard.set(showDriverUpdatePanelAtStartup, forKey: "showDriverUpdatePanelAtStartup") }
    }
    @Published var selectedCardID = UserDefaults.standard.string(forKey: "selectedCardID") {
        didSet { UserDefaults.standard.set(selectedCardID, forKey: "selectedCardID") }
    }

    // A service ID survives renames. Keep the PCI path for matching an
    // excluded card before its interface and network service have appeared.
    private static let loginExclusionsKey = "loginExclusions"
    @Published private var loginExclusions =
        UserDefaults.standard.dictionary(forKey: DriverManager.loginExclusionsKey) as? [String: String] ?? [:]

    var selectedCard: CardInfo? { cards.first { $0.id == selectedCardID } ?? cards.first }

    private var timer: Timer?
    private enum DriverOperation {
        case activate, remove, switchToSystem, uninstall
    }

    private enum DriverRemoval: String {
        case driver, app
    }

    private struct PendingOperation {
        let request: OSSystemExtensionRequest
        let kind: DriverOperation
        let previousState: DriverState
        let previousRemoval: DriverRemoval?
    }

    private var pendingOperation: PendingOperation?
    private var interactiveSessionStarted = false
    private static let modeKey = "driverMode"
    private static let driverRemovalKey = "driverRemoval"

    /// macOS 27 ships AppleEthernetRL, an in-kernel driver for some Realtek cards.
    static let appleDriverPath = "/System/Library/Extensions/IONetworkingFamily.kext/Contents/PlugIns/AppleEthernetRL.kext"
    var hasAppleDriver: Bool {
        ProcessInfo.processInfo.operatingSystemVersion.majorVersion >= 27 &&
        FileManager.default.fileExists(atPath: Self.appleDriverPath)
    }

    // The extension is installed or removed for all cards at once.
    var canUseSystemDriver: Bool {
        hasAppleDriver && !cards.isEmpty && cards.allSatisfy(\.matchesAppleDriver)
    }

    var shouldOfferDriverChoice: Bool {
        state == .enabled && mode == nil && canUseSystemDriver
    }

    @Published private(set) var mode =
        UserDefaults.standard.string(forKey: DriverManager.modeKey).flatMap(DriverMode.init(rawValue:)) {
        didSet { UserDefaults.standard.set(mode?.rawValue, forKey: Self.modeKey) }
    }

    /// macOS only activates a system extension from an app located in
    /// /Applications. Catch that before sysextd does, with a clearer message.
    var isInApplications: Bool {
        Bundle.main.bundleURL.standardizedFileURL.path.hasPrefix("/Applications/")
    }

    /// Copy the app into /Applications, relaunch it from there and quit.
    func moveToApplications() {
        guard !isInApplications, !isMovingToApplications else { return }
        moveToApplicationsError = nil
        let src = Bundle.main.bundleURL
        let dst = URL(fileURLWithPath: "/Applications").appendingPathComponent(src.lastPathComponent)
        do {
            // copyItem fails if an application is already installed at the destination.
            try FileManager.default.copyItem(at: src, to: dst)
        } catch {
            moveToApplicationsError = error.localizedDescription
            return
        }

        isMovingToApplications = true
        let config = NSWorkspace.OpenConfiguration()
        config.createsNewApplicationInstance = true
        NSWorkspace.shared.openApplication(at: dst, configuration: config) { [weak self] _, error in
            DispatchQueue.main.async {
                self?.isMovingToApplications = false
                if let error { self?.moveToApplicationsError = error.localizedDescription }
                else { NSApp.terminate(nil) }
            }
        }
    }

    func refreshLaunchAtLogin() {
        launchAtLogin = (SMAppService.mainApp.status == .enabled)
    }

    func startMonitoring() {
        refreshLaunchAtLogin()
        refreshHardware()
        guard timer == nil else { return }
        timer = Timer.scheduledTimer(withTimeInterval: 2, repeats: true) { [weak self] _ in
            self?.refreshHardware()
        }
    }

    func stopMonitoring() {
        timer?.invalidate()
        timer = nil
    }

    func startInteractiveSession() {
        guard !interactiveSessionStarted else { return }
        interactiveSessionStarted = true
        inspectInstalledDriver(allowStartupActions: true)
    }

    func refreshDriverApproval() {
        guard state == .waitingForApproval, pendingOperation == nil else { return }
        inspectInstalledDriver(allowStartupActions: false)
    }

    private func inspectInstalledDriver(allowStartupActions: Bool, requestedUpdate: DriverUpdate? = nil) {
        guard pendingOperation == nil, state != .rebootRequired else { return }
        guard isInApplications else { state = .wrongLocation; return }
        state = .checking
        propertiesQuery.query(identifier: Self.dextIdentifier) { [weak self] result in
            guard let self, self.state == .checking else { return }
            switch result {
            case .success(let properties):
                let enabled = self.enabledExtensions(in: properties)
                let update = self.findDriverUpdate(in: enabled)
                if !enabled.isEmpty {
                    self.state = .enabled
                    if let requestedUpdate, update == requestedUpdate {
                        self.activate()
                    } else if allowStartupActions {
                        if let update {
                            self.onDriverUpdate?(update)
                        } else if self.mode == .system && self.canUseSystemDriver {
                            self.submit(.switchToSystem)
                        }
                    }
                } else if properties.contains(where: \.isAwaitingUserApproval) {
                    self.state = .waitingForApproval
                } else if properties.contains(where: \.isUninstalling) {
                    self.state = .rebootRequired
                } else if allowStartupActions && properties.isEmpty && self.shouldActivateAtStartup {
                    self.activate()
                } else {
                    self.state = .notInstalled
                }
            case .failure(let error):
                self.availableDriverUpdate = nil
                self.state = .failed(error.localizedDescription)
            }
        }
    }

    private var driverRemoval: DriverRemoval? {
        get { UserDefaults.standard.string(forKey: Self.driverRemovalKey).flatMap(DriverRemoval.init(rawValue:)) }
        set { UserDefaults.standard.set(newValue?.rawValue, forKey: Self.driverRemovalKey) }
    }

    var wantsOurDriver: Bool { mode == .ours && driverRemoval == nil }
    var shouldFinishUninstallAfterRestart: Bool { driverRemoval == .app }

    private var shouldActivateAtStartup: Bool {
        driverRemoval == nil && (!hasAppleDriver || mode == .ours)
    }

    private func enabledExtensions(in properties: [OSSystemExtensionProperties]) -> [OSSystemExtensionProperties] {
        properties.filter { $0.isEnabled && !$0.isUninstalling && !$0.isAwaitingUserApproval }
    }

    private func findDriverUpdate(in enabled: [OSSystemExtensionProperties]) -> DriverUpdate? {
        let url = Bundle.main.bundleURL
            .appendingPathComponent("Contents/Library/SystemExtensions", isDirectory: true)
            .appendingPathComponent(Self.dextIdentifier + ".dext", isDirectory: true)
        guard let bundle = Bundle(url: url),
              let build = bundle.object(forInfoDictionaryKey: "CFBundleVersion") as? String,
              !build.isEmpty else {
            availableDriverUpdate = nil
            return nil
        }
        let release = bundle.object(forInfoDictionaryKey: "CFBundleShortVersionString") as? String ?? ""
        let bundled = DriverVersion(release: release, build: build)
        let versions = enabled.map { DriverVersion(release: $0.bundleShortVersion, build: $0.bundleVersion) }
        let update = DriverUpdate(enabledVersions: versions, bundled: bundled)
        availableDriverUpdate = update
        return update
    }

    func checkForDriverUpdateAtLogin(completion: @escaping () -> Void) {
        guard isInApplications && launchAtLogin else { completion(); return }
        propertiesQuery.query(identifier: Self.dextIdentifier) { [weak self] result in
            defer { completion() }
            guard let self else { return }
            switch result {
            case .success(let properties):
                _ = self.findDriverUpdate(in: self.enabledExtensions(in: properties))
            case .failure(let error):
                NSLog("RTL8127App: login version check failed: %@", error.localizedDescription)
            }
        }
    }

    func installDriverUpdate(_ update: DriverUpdate) {
        guard pendingOperation == nil, availableDriverUpdate == update else { return }
        interactiveSessionStarted = true
        inspectInstalledDriver(allowStartupActions: false, requestedUpdate: update)
    }

    func retryDriverCheck() {
        inspectInstalledDriver(allowStartupActions: true)
    }

    /// macOS 27+: keep Apple's driver. Removes ours if it is installed.
    func chooseSystemDriver() {
        guard canUseSystemDriver else { return }
        submit(.switchToSystem)
    }

    /// macOS 27+: install this driver.
    func chooseOurDriver() {
        mode = .ours
        if state != .enabled { activate() }
    }

    func setLaunchAtLogin(_ enabled: Bool) {
        do {
            if enabled { try SMAppService.mainApp.register() }
            else if [.enabled, .requiresApproval].contains(SMAppService.mainApp.status) {
                try SMAppService.mainApp.unregister()
            }
        } catch {
            NSLog("RTL8127App: login item %@ failed: %@", enabled ? "register" : "unregister", error.localizedDescription)
        }
        refreshLaunchAtLogin()
        if enabled && launchAtLogin {
            UNUserNotificationCenter.current().requestAuthorization(options: [.alert, .sound]) { _, _ in }
        }
    }

    func checksAtLogin(_ card: CardInfo) -> Bool {
        loginExclusions[card.loginID] == nil && loginExclusions[card.id] == nil &&
            !loginExclusions.values.contains(card.id)
    }

    func setCheckAtLogin(_ enabled: Bool, for card: CardInfo) {
        if enabled {
            loginExclusions = loginExclusions.filter {
                $0.key != card.loginID && $0.key != card.id && $0.value != card.id
            }
        } else {
            loginExclusions[card.loginID] = card.id
        }
        UserDefaults.standard.set(loginExclusions, forKey: Self.loginExclusionsKey)
    }

    func checkAtLogin(completion: @escaping () -> Void) {
        guard isInApplications && launchAtLogin else {
            completion()
            return
        }
        // Give Thunderbolt devices time to appear before inspecting their drivers.
        DispatchQueue.main.asyncAfter(deadline: .now() + 6) { [weak self] in
            guard let self, SMAppService.mainApp.status == .enabled else { completion(); return }
            self.refreshHardware()
            let requests = self.loginNotificationRequests()
            guard !requests.isEmpty else { completion(); return }

            let center = UNUserNotificationCenter.current()
            let pending = DispatchGroup()
            for request in requests {
                pending.enter()
                center.add(request) { error in
                    if let error { NSLog("RTL8127App: notification failed: %@", error.localizedDescription) }
                    pending.leave()
                }
            }
            pending.notify(queue: .main, execute: completion)
        }
    }

    private func loginNotificationRequests() -> [UNNotificationRequest] {
        let included = cards.filter(checksAtLogin)
        var requests: [UNNotificationRequest] = []

        let unattached = included.filter { $0.driver == nil }
        if !unattached.isEmpty {
            let names = unattached.map(\.displayName).formatted(.list(type: .and))
            requests.append(loginNotification(
                identifier: "driver-unattached",
                title: String(localized: "RTL8127: no driver attached"),
                body: String(localized: "No driver is attached to \(names). Open RTL8127App to check the driver status.")
            ))
        }

        if hasAppleDriver && wantsOurDriver {
            let heldByApple = included.filter(\.usesAppleDriver)
            if !heldByApple.isEmpty {
                let names = heldByApple.map(\.displayName).formatted(.list(type: .and))
                requests.append(loginNotification(
                    identifier: "replug",
                    title: String(localized: "RTL8127: unplug and replug the card"),
                    body: String(localized: "Unplug and replug \(names) to use the RTL8127 driver.")
                ))
            }
        }
        return requests
    }

    private func loginNotification(identifier: String, title: String, body: String) -> UNNotificationRequest {
        let content = UNMutableNotificationContent()
        content.title = title
        content.body = body
        content.sound = .default
        return UNNotificationRequest(identifier: identifier, content: content, trigger: nil)
    }

    /// Remove the driver, forget the settings and move the app to the Trash.
    func uninstallCompletely() {
        guard pendingOperation == nil else { return }
        switch state {
        case .enabled: submit(.uninstall)
        case .notInstalled: finishUninstall()
        default: break
        }
    }

    private func finishUninstall() {
        state = .removing
        setLaunchAtLogin(false)
        NSWorkspace.shared.recycle([Bundle.main.bundleURL]) { [weak self] _, error in
            DispatchQueue.main.async {
                guard let self else { return }
                if let error {
                    self.state = .failed(error.localizedDescription)
                } else {
                    self.stopMonitoring()
                    UserDefaults.standard.removePersistentDomain(forName: Bundle.main.bundleIdentifier ?? "net.wizzz.RTL8127App")
                    NSApp.terminate(nil)
                }
            }
        }
    }

    func refreshHardware() {
        let found = Hardware.scan()
        if found != cards { cards = found }
        if selectedCardID == nil { selectedCardID = found.first?.id }
    }

    private func activate() { submit(.activate) }

    func deactivate() { submit(.remove) }

    private func submit(_ kind: DriverOperation) {
        guard pendingOperation == nil, state != .rebootRequired else { return }
        guard isInApplications else { state = .wrongLocation; return }
        let request = kind == .activate
            ? OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: Self.dextIdentifier, queue: .main)
            : OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: Self.dextIdentifier, queue: .main)
        let previousState = availableDriverUpdate != nil ? .enabled : state
        pendingOperation = PendingOperation(request: request, kind: kind, previousState: previousState,
                                            previousRemoval: driverRemoval)
        // Remember an explicit removal even if the user quits before the request completes.
        if kind == .remove { driverRemoval = .driver }
        if kind == .uninstall { driverRemoval = .app }
        state = kind == .activate ? .installing : .removing
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    func openSettings() {
        NSWorkspace.shared.open(Self.settingsURL)
    }

    // MARK: OSSystemExtensionRequestDelegate

    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        guard let operation = pendingOperation, request === operation.request,
              operation.kind == .activate else { return .cancel }
        NSLog("RTL8127App: replacing driver %@ (%@) with %@ (%@)",
              existing.bundleShortVersion, existing.bundleVersion,
              ext.bundleShortVersion, ext.bundleVersion)
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        guard let operation = pendingOperation, request === operation.request,
              operation.kind == .activate, state != .waitingForApproval else { return }
        state = .waitingForApproval
        openSettings()
    }

    func request(_ request: OSSystemExtensionRequest,
                 didFinishWithResult result: OSSystemExtensionRequest.Result) {
        guard let operation = pendingOperation, request === operation.request else { return }
        NSLog("RTL8127App: request finished (%ld) in state %@", result.rawValue, String(describing: state))
        pendingOperation = nil
        finish(operation.kind, afterRestart: result == .willCompleteAfterReboot)
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        guard let operation = pendingOperation, request === operation.request else { return }
        pendingOperation = nil
        let ns = error as NSError
        NSLog("RTL8127App: request failed in state %@: %@ (%@ %ld)",
              String(describing: state), ns.localizedDescription, ns.domain, ns.code)
        if ns.domain == OSSystemExtensionErrorDomain && ns.code == OSSystemExtensionError.extensionNotFound.rawValue
            && operation.kind != .activate {
            finish(operation.kind, afterRestart: false)
            return
        }

        driverRemoval = operation.previousRemoval
        if ns.domain == OSSystemExtensionErrorDomain && ns.code == OSSystemExtensionError.requestCanceled.rawValue {
            state = operation.previousState == .checking ? .notInstalled : operation.previousState
        } else {
            state = .failed(error.localizedDescription)
        }
    }

    private func finish(_ operation: DriverOperation, afterRestart: Bool) {
        availableDriverUpdate = nil
        if operation == .activate {
            driverRemoval = nil
        } else if operation == .switchToSystem {
            mode = .system
        }

        if afterRestart {
            state = .rebootRequired
        } else if operation == .uninstall {
            finishUninstall()
            return
        } else {
            state = operation == .activate ? .enabled : .notInstalled
        }
        refreshHardware()
    }
}

// MARK: - UI

private struct DriverUpdateView: View {
    static let icon = "arrow.down.circle.fill"

    let update: DriverUpdate
    let later: () -> Void
    let install: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 18) {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: Self.icon)
                    .font(.system(size: 29))
                    .foregroundStyle(Color.accentColor)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 4) {
                    Text("Driver version mismatch")
                        .font(.headline)
                    Text("Update the enabled extension to the version bundled with this app.")
                        .foregroundStyle(.secondary)
                }
            }
            Grid(alignment: .leading, horizontalSpacing: 20, verticalSpacing: 8) {
                GridRow {
                    Text("Enabled extension")
                    Text(update.enabled.displayName).monospacedDigit()
                }
                GridRow {
                    Text("Bundled extension")
                    Text(update.bundled.displayName).monospacedDigit()
                }
            }
            HStack {
                Spacer()
                Button("Later", action: later)
                    .keyboardShortcut(.cancelAction)
                Button("Update", action: install)
                    .buttonStyle(.borderedProminent)
            }
        }
        .frame(width: 348, alignment: .leading)
        .padding(22)
    }
}

struct StatusRow<Detail: View>: View {
    let icon: String
    let color: Color
    let title: LocalizedStringKey
    let titleSuffix: String?
    let detail: Detail

    init(icon: String, color: Color, title: LocalizedStringKey, titleSuffix: String? = nil,
         @ViewBuilder detail: () -> Detail) {
        self.icon = icon
        self.color = color
        self.title = title
        self.titleSuffix = titleSuffix
        self.detail = detail()
    }

    var body: some View {
        HStack(alignment: .top, spacing: 14) {
            Image(systemName: icon)
                .font(.title2)
                .foregroundStyle(color)
                .frame(width: 28)
            VStack(alignment: .leading, spacing: 4) {
                HStack(alignment: .firstTextBaseline, spacing: 4) {
                    Text(title)
                    if let titleSuffix {
                        Text(verbatim: "-").accessibilityHidden(true)
                        Text(verbatim: titleSuffix)
                    }
                }
                .font(.headline)
                .accessibilityElement(children: .combine)
                detail
            }
            Spacer(minLength: 0)
        }
    }
}

private struct AppSettingsView: View {
    @ObservedObject var manager: DriverManager
    let setMenuBarMode: (Bool) -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            settingsSwitch("Launch at Login", isOn: Binding(
                get: { manager.launchAtLogin },
                set: { manager.setLaunchAtLogin($0) }
            ))
            settingsSwitch("Menu Bar Item", isOn: Binding(
                get: { manager.menuBarMode },
                set: setMenuBarMode
            ))
            settingsSwitch("Prompt for Driver Updates on Startup", isOn: $manager.showDriverUpdatePanelAtStartup)
            Divider()
            Link("Help and reporting", destination: URL(string: "https://github.com/stefb69/RTL812xLucy")!)
                .font(.footnote)
        }
        .toggleStyle(.switch)
        .frame(width: 380, alignment: .leading)
        .padding(20)
    }

    private func settingsSwitch(_ title: LocalizedStringKey, isOn: Binding<Bool>) -> some View {
        HStack {
            Text(title)
                .fixedSize(horizontal: false, vertical: true)
                .accessibilityHidden(true)
            Spacer(minLength: 8)
            Toggle(title, isOn: isOn).labelsHidden()
        }
    }
}

struct ContentView: View {
    @ObservedObject var manager: DriverManager
    let reviewDriverUpdate: (DriverUpdate) -> Void
    @State private var confirmUninstall = false
    @State private var detailsExpanded = false
    @State private var linkOptionsExpanded = false

    var body: some View {
        NavigationSplitView {
            VStack(spacing: 0) {
                if manager.cards.isEmpty {
                    Text("No compatible interfaces")
                        .foregroundStyle(.secondary)
                        .multilineTextAlignment(.center)
                        .padding()
                        .frame(maxWidth: .infinity, maxHeight: .infinity)
                } else {
                    List(selection: Binding(
                        get: { manager.selectedCard?.id },
                        set: { if let id = $0 { manager.selectedCardID = id } }
                    )) {
                        ForEach(manager.cards) { card in
                            Text(card.displayName)
                                .tag(card.id)
                        }
                    }
                }
            }
            .navigationSplitViewColumnWidth(min: 200, ideal: 240)
        } detail: {
            ScrollView {
                VStack(alignment: .leading, spacing: 20) {
                    driverRow
                    if !manager.cards.isEmpty {
                        Divider()
                        cardRow
                        linkRow
                    }
                    if let card = manager.selectedCard {
                        Toggle("Include this interface in driver check on login", isOn: Binding(
                            get: { manager.checksAtLogin(card) },
                            set: { manager.setCheckAtLogin($0, for: card) }
                        ))
                        .toggleStyle(.checkbox)
                        .disabled(!manager.launchAtLogin)
                    }
                    Divider()
                    appActions
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(24)
            }
            .navigationTitle("RTL8127 10GbE Driver")
        }
        .frame(minWidth: 660, minHeight: 390)
        .confirmationDialog("Uninstall the RTL8127 driver?", isPresented: $confirmUninstall, titleVisibility: .visible) {
            Button("Uninstall", role: .destructive) {
                manager.uninstallCompletely()
            }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text("This removes the driver and moves this app to the Trash.")
        }
    }

    private var appActions: some View {
        HStack {
            Spacer()
            if manager.state == .enabled, let update = manager.availableDriverUpdate {
                Button("Update Driver…") { reviewDriverUpdate(update) }
                    .font(.footnote)
            }
            if manager.state == .enabled && !manager.shouldOfferDriverChoice {
                Button("Remove Driver…") { manager.deactivate() }
                    .font(.footnote)
            }
            if manager.state == .enabled || manager.state == .notInstalled {
                Button("Uninstall Completely…") { confirmUninstall = true }
                    .font(.footnote)
            }
        }
    }

    // The extension applies to all supported interfaces.
    @ViewBuilder private var driverRow: some View {
        switch manager.state {
        case .wrongLocation:
            StatusRow(icon: "folder.badge.questionmark", color: .orange, title: "Move this app to Applications") {
                Text("macOS only installs drivers from apps located in the Applications folder.")
                if let error = manager.moveToApplicationsError {
                    Text(error).font(.footnote)
                }
                Button("Move to Applications") { manager.moveToApplications() }
                    .buttonStyle(.borderedProminent)
                    .disabled(manager.isMovingToApplications)
                    .padding(.top, 4)
            }
        case .checking:
            StatusRow(icon: "circle.dotted", color: .secondary, title: "Driver") {
                Text("Checking…").foregroundStyle(.secondary)
            }
        case .installing:
            StatusRow(icon: "arrow.down.circle", color: .blue, title: "Driver") {
                HStack(spacing: 8) { ProgressView().controlSize(.small); Text("Installing…") }
                    .foregroundStyle(.secondary)
            }
        case .removing:
            StatusRow(icon: "arrow.up.circle", color: .blue, title: "Driver") {
                HStack(spacing: 8) { ProgressView().controlSize(.small); Text("Removing…") }
                    .foregroundStyle(.secondary)
            }
        case .notInstalled:
            if manager.canUseSystemDriver && manager.cards.allSatisfy(\.usesAppleDriver) {
                StatusRow(icon: "checkmark.circle.fill", color: .green, title: "Using the macOS driver") {
                    Text("This driver is not installed; macOS drives the card itself. Install it for jumbo frames (MTU up to 9000) or if the macOS driver gives you trouble.")
                        .foregroundStyle(.secondary)
                    Button("Use this driver instead…") { manager.chooseOurDriver() }
                        .padding(.top, 4)
                }
            } else {
                StatusRow(icon: "circle.dotted", color: .secondary, title: "Driver not installed") {
                    Button("Use this driver") { manager.chooseOurDriver() }
                        .buttonStyle(.borderedProminent)
                }
            }
        case .waitingForApproval:
            StatusRow(icon: "exclamationmark.circle.fill", color: .orange, title: "Driver needs your approval") {
                Text("macOS asks you to allow it once. In System Settings, turn on the switch next to **RTL8127App**, then come back here.")
                Button("Open System Settings") { manager.openSettings() }
                    .buttonStyle(.borderedProminent)
                    .padding(.top, 4)
            }
        case .enabled:
            let mismatch = manager.availableDriverUpdate != nil
            let offerChoice = manager.shouldOfferDriverChoice
            let title: LocalizedStringKey = if mismatch {
                "Driver installed - version mismatch"
            } else if offerChoice {
                "macOS includes a driver for this card"
            } else {
                "Driver installed"
            }
            StatusRow(icon: mismatch ? DriverUpdateView.icon : (offerChoice ? "questionmark.circle.fill" : "checkmark.circle.fill"),
                      color: mismatch ? .accentColor : (offerChoice ? .orange : .green),
                      title: title) {
                if offerChoice {
                    Text("macOS 27 and later include their own driver for Realtek RTL8125, RTL8126 and RTL8127 cards. This driver adds jumbo frames (MTU up to 9000) and can replace it. The macOS driver may take the card at startup. If it does, unplug and replug the card to use this driver. The app can remind you at login. Which driver do you want to use?")
                    HStack {
                        Button("Use the macOS driver") { manager.chooseSystemDriver() }
                            .buttonStyle(.borderedProminent)
                        Button("Use this driver") { manager.chooseOurDriver() }
                    }
                    .padding(.top, 4)
                } else if manager.cards.isEmpty {
                    Text("Connect a compatible adapter to view its status.")
                        .foregroundStyle(.secondary)
                } else if manager.canUseSystemDriver {
                    Text("The macOS driver may take the card at startup. If it does, unplug and replug the card to use this driver.")
                        .foregroundStyle(.secondary)
                } else {
                    Text("Loads automatically whenever a supported card is connected.")
                        .foregroundStyle(.secondary)
                }
            }
        case .rebootRequired:
            StatusRow(icon: "arrow.clockwise.circle.fill", color: .orange, title: "Restart required") {
                Text("Restart your Mac to finish applying the driver change.")
                if manager.shouldFinishUninstallAfterRestart {
                    Text("After restarting, open this app and choose Uninstall Completely again.")
                        .foregroundStyle(.secondary)
                }
            }
        case .failed(let message):
            StatusRow(icon: "xmark.circle.fill", color: .red, title: "Installation failed") {
                Text(message).font(.footnote.monospaced())
                HStack {
                    if let update = manager.availableDriverUpdate {
                        Button("Update Driver…") { reviewDriverUpdate(update) }
                    } else {
                        Button("Try again") { manager.retryDriverCheck() }
                    }
                    if manager.canUseSystemDriver {
                        Button("Use the macOS driver") { manager.chooseSystemDriver() }
                    }
                }
                .padding(.top, 4)
            }
        }
    }

    // Step 2: is a card present, and is the driver attached to it.
    @ViewBuilder private var cardRow: some View {
        if let card = manager.selectedCard {
            let attached = card.driver != nil
            let replug = card.usesAppleDriver && manager.wantsOurDriver
            StatusRow(icon: replug ? "exclamationmark.circle.fill" : (attached ? "checkmark.circle.fill" : "circle.dotted"),
                      color: replug ? .orange : (attached ? .green : .secondary),
                      title: "\(card.model) detected") {
                if replug {
                    Text("Connected via \(card.location), held by the macOS driver. Unplug and replug the card to switch to this driver.")
                        .foregroundStyle(.secondary)
                } else if card.usesAppleDriver {
                    Text("Connected via \(card.location), handled by the macOS driver.")
                        .foregroundStyle(.secondary)
                } else if card.usesOurDriver && manager.state == .notInstalled && manager.canUseSystemDriver {
                    Text("Connected via \(card.location), still attached to this driver. Unplug and replug the card so macOS takes it over.")
                        .foregroundStyle(.secondary)
                } else if attached {
                    Text("Connected via \(card.location), driver attached.")
                        .foregroundStyle(.secondary)
                } else if manager.state == .enabled {
                    Text("Connected via \(card.location). Driver not attached yet — this can take a few seconds. If it stays like this, unplug and replug the card.")
                        .foregroundStyle(.secondary)
                } else {
                    Text("Connected via \(card.location). Finish the driver installation above.")
                        .foregroundStyle(.secondary)
                }
                CardDetails(card: card, isExpanded: $detailsExpanded).id(card.id)
            }
        } else {
            StatusRow(icon: "circle.dotted", color: .secondary, title: "Interface unavailable") {
                Text("Select a compatible interface or reconnect the selected adapter.")
                    .foregroundStyle(.secondary)
            }
        }
    }

    // Step 3: the network link.
    @ViewBuilder private var linkRow: some View {
        if let card = manager.selectedCard {
            let up = card.linkUp
            let speed = up == true ? card.speedMbps : nil
            StatusRow(icon: up == false ? "network.slash" : "network",
                      color: up == true ? .green : (up == false ? .orange : .secondary),
                      title: up == true ? "Link up" : (up == false ? "No link" : "Network"),
                      titleSuffix: speed.map(linkSpeedText)) {
                VStack(alignment: .leading, spacing: 4) {
                    if let mtu = card.mtu {
                        Text("MTU \(String(mtu))").bold()
                    }
                    if card.interface != nil || card.macAddress != nil || card.ipv4 != nil {
                        ViewThatFits(in: .horizontal) {
                            HStack(spacing: 8) { linkAddresses(card) }
                            VStack(alignment: .leading, spacing: 4) { linkAddresses(card) }
                        }
                    }
                }
                .foregroundStyle(.secondary)

                if up == true {
                    Text("Configure it like any Ethernet port in System Settings › Network.")
                        .font(.footnote).foregroundStyle(.secondary)
                } else if up == false {
                    Text("Check the cable, the SFP+ module or DAC, and the switch port.")
                        .foregroundStyle(.secondary)
                } else {
                    Text("Link status appears once a driver is attached to a card.")
                        .foregroundStyle(.secondary)
                }
                if card.interface != nil {
                    DisclosureGroup("Link Options", isExpanded: $linkOptionsExpanded) {
                        linkOptions(card.linkOptions)
                            .frame(maxWidth: .infinity, alignment: .leading)
                            .padding(.top, 4)
                    }
                    .font(.footnote)
                }
            }
        }
    }

    @ViewBuilder private func linkOptions(_ options: [String]?) -> some View {
        if let options, !options.isEmpty {
            Text(options.joined(separator: ", "))
                .monospaced()
                .fixedSize(horizontal: false, vertical: true)
                .textSelection(.enabled)
        } else if options != nil {
            Text("No link options enabled.")
                .foregroundStyle(.secondary)
        } else {
            Text("Link options unavailable.")
                .foregroundStyle(.secondary)
        }
    }

    @ViewBuilder private func linkAddresses(_ card: CardInfo) -> some View {
        if let name = card.interface { Text(name).textSelection(.enabled) }
        if let mac = card.macAddress { Text(mac).monospaced().textSelection(.enabled) }
        if let ip = card.ipv4 { Text(ip).monospaced().textSelection(.enabled) }
    }
}


private struct CardDetails: View {
    let card: CardInfo
    @Binding var isExpanded: Bool
    @State private var pathFormat: PathFormat = .address

    private struct CycleButtonStyle: ButtonStyle {
        private static let symbolName: String = {
            let symbol = "arrow.trianglehead.2.clockwise.rotate.90"
            return NSImage(systemSymbolName: symbol, accessibilityDescription: nil) != nil
                ? symbol : "arrow.triangle.2.circlepath"
        }()

        func makeBody(configuration: Configuration) -> some View {
            Image(systemName: Self.symbolName)
                .font(.system(size: 11, weight: .semibold))
                .background {
                    if configuration.isPressed {
                        Circle()
                            .fill(.primary.opacity(0.14))
                            .frame(width: 14, height: 14)
                            .shadow(color: .black.opacity(0.3), radius: 2, y: 1)
                    }
                }
                .offset(y: -1)
                .frame(width: 16, height: 12)
                .contentShape(Rectangle())
        }
    }

    private enum PathFormat: CaseIterable, Hashable {
        case address, pci, registry, named

        var title: LocalizedStringKey {
            switch self {
            case .address: "PCI Bus Address"
            case .pci: "PCI Path"
            case .registry: "IORegistry Path"
            case .named: "Named PCI Path"
            }
        }
    }

    private func path(for format: PathFormat) -> String? {
        switch format {
        case .address: card.pciAddress
        case .pci: card.pciPath
        case .registry: card.registryPath
        case .named: card.namedPCIPath
        }
    }

    var body: some View {
        let formats = PathFormat.allCases.filter { path(for: $0) != nil }
        // The IORegistry path is always available.
        let index = formats.firstIndex(of: pathFormat) ?? 0
        let format = formats[index]

        return DisclosureGroup("Details", isExpanded: $isExpanded) {
            Grid(alignment: .leading, horizontalSpacing: 12, verticalSpacing: 4) {
                GridRow {
                    Text("Vendor ID")
                    Text(String(format: "0x%04x", Int(card.vendorID))).monospaced().textSelection(.enabled)
                }
                GridRow {
                    Text("Device ID")
                    Text(String(format: "0x%04x", Int(card.deviceID))).monospaced().textSelection(.enabled)
                }
                GridRow(alignment: .top) {
                    HStack(alignment: .top, spacing: 5) {
                        ZStack(alignment: .leading) {
                            // Reserve room for the widest translated heading in every format.
                            ForEach(PathFormat.allCases, id: \.self) { candidate in
                                Text(candidate.title).hidden().accessibilityHidden(true)
                            }
                            Text(format.title)
                        }
                        .fixedSize(horizontal: true, vertical: false)

                        if formats.count > 1 {
                            Button("Cycle device path format") {
                                pathFormat = formats[(index + 1) % formats.count]
                            }
                            .buttonStyle(CycleButtonStyle())
                            .accessibilityLabel("Cycle device path format")
                            .help("Cycle device path format")
                        }
                    }
                    pathText(path(for: format) ?? card.registryPath)
                        .textSelection(.enabled)
                }
                if let driver = card.driver {
                    GridRow {
                        Text("Driver")
                        Text(driver).monospaced().textSelection(.enabled)
                    }
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.top, 4)
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .font(.footnote)
    }

    private func pathText(_ path: String) -> some View {
        Text(path)
            .monospaced()
            .multilineTextAlignment(.leading)
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
    }
}
