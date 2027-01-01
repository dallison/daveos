import SwiftUI
import AppKit

struct ConfigOption: Identifiable {
    let key: String
    let category: String
    let label: String
    let description: String
    let deps: [String]
    var id: String { key }
}

let kCategories: [String] = [
    "Kernel Subsystems",
    "Safety",
    "Kernel Modules (.ko)",
    "Services (Adastra)",
    "Dev Tools & Languages",
    "Editors & Apps",
    "Networking",
    "Compression",
    "Utilities & Demos",
]

let kOptions: [ConfigOption] = [
    // Kernel Subsystems
    ConfigOption(key: "kernel_tcp", category: "Kernel Subsystems", label: "TCP Support",
                 description: "TCP runs only in netd with kernel_services, otherwise in the kernel. Required by SSH, HTTP, FTP, Telnet.", deps: []),
    ConfigOption(key: "kernel_udp", category: "Kernel Subsystems", label: "UDP Support",
                 description: "UDP runs only in netd with kernel_services, otherwise in the kernel. Required by DHCP, DNS, NTP.", deps: []),
    ConfigOption(key: "kernel_ipv6", category: "Kernel Subsystems", label: "IPv6 Stack",
                 description: "Built-in IPv6 neighbor discovery, ICMPv6, and dual-stack sockets.", deps: []),
    ConfigOption(key: "kernel_packet", category: "Kernel Subsystems", label: "AF_PACKET Raw Sockets",
                 description: "Raw Ethernet frame capture sockets (kernel/net/packet.cc). Used by tcpdump.", deps: []),
    ConfigOption(key: "kernel_wifi", category: "Kernel Subsystems", label: "Wi-Fi (CYW43455 + WPA2)",
                 description: "Broadcom CYW43455 SDIO Wi-Fi driver, WPA2-PSK crypto, and Pi firmware blobs.", deps: []),
    ConfigOption(key: "kernel_usb_xhci", category: "Kernel Subsystems", label: "USB xHCI Host",
                 description: "PCI xHCI USB host controller, HID keyboard and mouse drivers.", deps: []),
    ConfigOption(key: "kernel_sound", category: "Kernel Subsystems", label: "VirtIO Sound",
                 description: "VirtIO audio output driver (kernel/dev/virtio_snd.cc).", deps: []),
    ConfigOption(key: "kernel_squashfs", category: "Kernel Subsystems", label: "SquashFS Filesystem",
                 description: "Read-only compressed SquashFS 4.0 filesystem driver.", deps: []),
    ConfigOption(key: "kernel_davefs", category: "Kernel Subsystems", label: "DaveFS Filesystem",
                 description: "Legacy DaveFS filesystem registration (ext4 remains the primary rootfs).", deps: []),
    ConfigOption(key: "kernel_loop", category: "Kernel Subsystems", label: "Loop Block Devices",
                 description: "/dev/loop0..3 file-backed block devices.", deps: []),
    ConfigOption(key: "kernel_sysvipc", category: "Kernel Subsystems", label: "System V IPC",
                 description: "SysV shared memory, message queues, and semaphores (kernel/proc/sysvipc.cc).", deps: []),
    ConfigOption(key: "kernel_bpf", category: "Kernel Subsystems", label: "BPF / seccomp",
                 description: "Kernel eBPF engine and classic BPF translation for seccomp. Required by Chromium.", deps: []),
    ConfigOption(key: "kernel_services", category: "Kernel Subsystems", label: "Kernel mode",
                 description: "Microkernel: userspace drivers and IP stack (netd). Monolithic: kernel drivers and IP stack.", deps: []),
    ConfigOption(key: "kernel_ext4", category: "Kernel Subsystems", label: "ext4 in the microkernel",
                 description: "On: faster boot and a smaller kernel image, using the kernel ext4 and root disk drivers. Off: isolate them in userspace (ext4d, virtioblkd) on QEMU. Monolithic kernels always use kernel ext4.", deps: []),

    ConfigOption(key: "kernel_safety", category: "Safety", label: "Kernel safety overlay",
                 description: "W^X, guarded stacks, alignment/SError, watchdog, hidden user frames, budgets, syscall allowlist, SMMU on QEMU, and the EL2 monitor. Combinable with all/rtos/server/minimal/development.",
                 deps: []),

    // Kernel Modules (.ko)
    ConfigOption(key: "kmod_virtio_net", category: "Kernel Modules (.ko)", label: "virtio_net.ko",
                 description: "QEMU VirtIO Ethernet NIC loadable kernel module.", deps: []),
    ConfigOption(key: "kmod_hdmi", category: "Kernel Modules (.ko)", label: "hdmi.ko",
                 description: "HDMI / ramfb framebuffer loadable kernel module.", deps: []),
    ConfigOption(key: "kmod_usb_storage", category: "Kernel Modules (.ko)", label: "usb_storage.ko",
                 description: "USB mass-storage block device kernel module.", deps: ["kernel_usb_xhci"]),
    ConfigOption(key: "kmod_dbus", category: "Kernel Modules (.ko)", label: "dbus.ko",
                 description: "D-Bus name ownership, subscriptions and routing module.", deps: []),
    ConfigOption(key: "kmod_gpio", category: "Kernel Modules (.ko)", label: "gpio.ko + libgpio.so",
                 description: "GPIO character device kernel module and userspace library/header.", deps: []),
    ConfigOption(key: "kmod_i2c", category: "Kernel Modules (.ko)", label: "i2c.ko + libi2c.so",
                 description: "I2C bus kernel module and userspace library/header.", deps: []),
    ConfigOption(key: "kmod_spi", category: "Kernel Modules (.ko)", label: "spi.ko + libspi.so",
                 description: "SPI bus kernel module and userspace library/header.", deps: []),
    ConfigOption(key: "kmod_demo", category: "Kernel Modules (.ko)", label: "demo.ko",
                 description: "Example loadable kernel module for insmod/rmmod testing.", deps: []),

    // Services (Adastra)
    ConfigOption(key: "svc_adastra", category: "Services (Adastra)", label: "Adastra Launcher",
                 description: "FlightDirector / StageZero service supervisor and /etc/flight configs.", deps: []),
    ConfigOption(key: "svc_syslogd", category: "Services (Adastra)", label: "syslogd",
                 description: "System logging daemon (/sbin/syslogd) and flight config.", deps: []),
    ConfigOption(key: "svc_network", category: "Services (Adastra)", label: "Network / DHCP",
                 description: "DHCP client (/sbin/dhcp) and automatic network bring-up.", deps: ["kernel_udp"]),
    ConfigOption(key: "svc_ntp", category: "Services (Adastra)", label: "NTP Time Sync",
                 description: "SNTP client (/sbin/ntpdate) for wall-clock synchronization.", deps: ["kernel_udp"]),
    ConfigOption(key: "svc_sshd", category: "Services (Adastra)", label: "SSH Server (Dropbear)",
                 description: "Dropbear SSH daemon (/sbin/sshd, dropbearkey) and flight config.", deps: ["kernel_tcp"]),
    ConfigOption(key: "svc_telnetd", category: "Services (Adastra)", label: "Telnet Server",
                 description: "Telnet daemon (/sbin/telnetd) for QEMU development.", deps: ["kernel_tcp"]),
    ConfigOption(key: "svc_ftpd", category: "Services (Adastra)", label: "FTP Server",
                 description: "FTP daemon (/sbin/ftpd) for QEMU development.", deps: ["kernel_tcp"]),
    ConfigOption(key: "svc_davewm", category: "Services (Adastra)", label: "DaveWM Graphics & Terminal",
                 description: "DaveWM window manager, dave-terminal, fbterm, gfxdemo, and HDMI flight configs.", deps: ["kmod_hdmi"]),
    ConfigOption(key: "svc_x11", category: "Services (Adastra)", label: "X11 Server & Clients",
                 description: "Rootless X11 server (/bin/xserver) autostarted by AdAstra, hosted by DaveWM, libX11/libxcb runtime, x11demo, xlibdemo, and Debian ico.", deps: ["svc_davewm"]),
    ConfigOption(key: "svc_dbus", category: "Services (Adastra)", label: "D-Bus system and session buses",
                 description: "Davebusd uses the libdbus wire codec packaged with Chromium.", deps: ["kmod_dbus", "pkg_chromium"]),
    ConfigOption(key: "svc_wayland", category: "Services (Adastra)", label: "Wayland Compositor & Clients",
                 description: "Wayland compositor (/bin/waycomp) hosted by DaveWM, prebuilt libwayland, and /bin/waydemo.", deps: ["svc_davewm"]),
    ConfigOption(key: "svc_netd", category: "Services (Adastra)", label: "Autostart netd",
                 description: "Start the network stack when kernel_services is enabled. If unchecked, start netd manually before network clients including DHCP.", deps: []),
    ConfigOption(key: "svc_netnic", category: "Services (Adastra)", label: "Autostart userspace NIC",
                 description: "Start virtionetd or genetd when kernel_services is enabled.", deps: []),

    // Dev Tools & Languages
    ConfigOption(key: "pkg_devtools", category: "Dev Tools & Languages", label: "DaveCC Toolchain & Debugger",
                 description: "Self-hosted davecc/daveld/archivist, target libcs, /usr/include, davedb, make, nm, size, ldd, strace.", deps: []),
    ConfigOption(key: "pkg_python", category: "Dev Tools & Languages", label: "Python 3.13",
                 description: "CPython 3.13 interpreter, standard library, and libffi.", deps: []),
    ConfigOption(key: "pkg_java", category: "Dev Tools & Languages", label: "OpenJDK 21 (Java)",
                 description: "OpenJDK 21 Zero runtime & javac (when build/openjdk.tar is staged).", deps: []),
    ConfigOption(key: "pkg_aikido", category: "Dev Tools & Languages", label: "Aikido",
                 description: "Aikido scripting language runtime.", deps: []),
    ConfigOption(key: "pkg_wasm", category: "Dev Tools & Languages", label: "WebAssembly Renderer",
                 description: "wasm-render runtime and gfxdemo.wasm sample.", deps: []),

    // Editors & Apps
    ConfigOption(key: "pkg_vim", category: "Editors & Apps", label: "Vim 9.2",
                 description: "Vim text editor, runtime files, and /usr/share/vim/vimrc.", deps: []),
    ConfigOption(key: "pkg_ed", category: "Editors & Apps", label: "ed Line Editor",
                 description: "Classic POSIX line editor (/bin/ed).", deps: []),
    ConfigOption(key: "pkg_curio_apps", category: "Editors & Apps", label: "Curio TUI Tools",
                 description: "Activity monitor (actmon), tput, clear, and reset.", deps: []),
    ConfigOption(key: "pkg_bbc", category: "Editors & Apps", label: "BBC Micro Emulator",
                 description: "BBC Micro / Master emulator (bbc, cumana) and ROM/disc images.", deps: []),
    ConfigOption(key: "pkg_doom", category: "Editors & Apps", label: "Doom",
                 description: "doomgeneric (/bin/doom) with Freedoom IWADs in a davewm window.",
                 deps: ["svc_davewm"]),
    ConfigOption(key: "pkg_chromium", category: "Editors & Apps", label: "Chromium Browser",
                 description: "Debian prebuilt Chromium, recursive shared libraries, fonts, and X11 Ozone flags. Run user/linux-dyn/fetch_chromium.sh first.",
                 deps: ["svc_x11", "pkg_compression", "kernel_bpf"]),

    // Networking
    ConfigOption(key: "pkg_curl", category: "Networking", label: "curl",
                 description: "curl HTTP/HTTPS transfer utility.", deps: ["kernel_tcp"]),
    ConfigOption(key: "pkg_wget", category: "Networking", label: "wget",
                 description: "wget HTTP/HTTPS downloader.", deps: ["kernel_tcp"]),
    ConfigOption(key: "pkg_net_tools", category: "Networking", label: "Network Utilities",
                 description: "ping, ifconfig, route, netstat, nc, tcpdump, wifi, udptest, tcptest.", deps: []),

    // Compression
    ConfigOption(key: "pkg_compression", category: "Compression", label: "Compression & Archives",
                 description: "tar, pax, gzip/gunzip/zcat, zip/unzip, zstd, xz, bzip2, lz4, brotli and shared codec libs.", deps: []),

    // Utilities & Demos
    ConfigOption(key: "pkg_text_utils", category: "Utilities & Demos", label: "POSIX Text Utilities",
                 description: "grep, sed, awk, diff, head, tail, wc, sort, uniq, tr, cut, tee, xargs, bc, hexdump, md5sum, shasum.", deps: []),
    ConfigOption(key: "pkg_sys_utils", category: "Utilities & Demos", label: "System Utilities",
                 description: "dmesg, free, uptime, df, du, find, dd, fdisk, blkid, mksquashfs, losetup, lspci, dpkg, subspacedump.", deps: []),
    ConfigOption(key: "pkg_perf", category: "Utilities & Demos", label: "perf Profiler",
                 description: "/bin/perf stat, record, and report using /proc/perf samples and /proc/kstat counters.", deps: []),
    ConfigOption(key: "pkg_demos", category: "Utilities & Demos", label: "Smoke & Demo Binaries",
                 description: "Test/demo ELFs under /bin/demo, USER_ASM, vt_check, fido_check, subspace demos, and test DSOs.", deps: []),
]

// Not part of a feature profile, and off unless selected.
let kOverlayKeys = ["kernel_safety", "kernel_services", "kernel_ext4"]
// Network profiles select autostart, but older configs that omit it stay off.
let kDefaultOffKeys = kOverlayKeys + ["svc_netd", "svc_netnic"]
let kSafetyIncompatible = ["kmod_demo", "pkg_chromium", "pkg_wasm", "kernel_wifi"]

func profileValues(_ name: String) -> [String: Bool] {
    var allTrue: [String: Bool] = [:]
    for opt in kOptions { allTrue[opt.key] = !kOverlayKeys.contains(opt.key) }

    func only(_ keys: Set<String>) -> [String: Bool] {
        var d: [String: Bool] = [:]
        for opt in kOptions { d[opt.key] = keys.contains(opt.key) }
        return d
    }

    switch name {
    case "all":
        return allTrue
    case "development":
        var d = allTrue
        for k in ["pkg_bbc", "pkg_demos", "kmod_demo", "svc_telnetd", "svc_ftpd"] { d[k] = false }
        return d
    case "server":
        return only([
            "kernel_tcp", "kernel_udp", "kernel_ipv6", "kernel_packet",
            "kernel_squashfs", "kernel_loop", "kernel_sysvipc", "kmod_virtio_net",
            "svc_adastra", "svc_syslogd", "svc_network", "svc_ntp", "svc_sshd",
            "svc_netd", "svc_netnic",
            "pkg_vim", "pkg_ed", "pkg_curio_apps",
            "pkg_curl", "pkg_wget", "pkg_net_tools",
            "pkg_compression", "pkg_text_utils", "pkg_sys_utils", "pkg_perf",
        ])
    case "minimal":
        return only([
            "kernel_tcp", "kernel_udp", "kernel_sysvipc", "kmod_virtio_net",
            "svc_adastra", "svc_syslogd", "svc_network", "svc_netd", "svc_netnic",
            "pkg_net_tools", "pkg_sys_utils", "pkg_perf",
        ])
    case "rtos":
        return only(["kmod_gpio", "kmod_i2c", "kmod_spi"])
    default:
        return allTrue
    }
}

func resolveDependencies(_ values: inout [String: Bool]) {
    var changed = true
    while changed {
        changed = false
        for opt in kOptions where values[opt.key] == true {
            for dep in opt.deps where values[dep] != true {
                values[dep] = true
                changed = true
            }
        }
    }
}

struct CustomProfileFile: Codable {
    let description: String?
    let config: [String: Bool]
}

let kBuiltinProfiles = ["all", "development", "server", "minimal", "rtos"]

final class ConfigModel: ObservableObject {
    @Published var values: [String: Bool] = profileValues("all")
    @Published var selectedCategory: String = kCategories[0]
    @Published var searchText: String = ""
    @Published var statusMessage: String = ""
    @Published var isDirty: Bool = false
    @Published var customProfiles: [String: [String: Bool]] = [:]

    let configURL: URL
    let profilesDirURL: URL

    init() {
        // Locate daveos_config.bzl relative to the app bundle or current directory.
        let envPath = ProcessInfo.processInfo.environment["DAVEOS_CONFIG"]
        if let p = envPath {
            self.configURL = URL(fileURLWithPath: p)
        } else {
            let dir = URL(fileURLWithPath: FileManager.default.currentDirectoryPath)
            let bundleDir = Bundle.main.bundleURL.deletingLastPathComponent()
            let candidates = [
                dir.appendingPathComponent("daveos_config.bzl"),
                bundleDir.appendingPathComponent("../../../daveos_config.bzl").standardized,
                URL(fileURLWithPath: NSHomeDirectory()).appendingPathComponent("daveos/daveos_config.bzl"),
            ]
            self.configURL = candidates.first(where: { FileManager.default.fileExists(atPath: $0.path) })
                ?? dir.appendingPathComponent("daveos_config.bzl")
        }
        self.profilesDirURL = self.configURL
            .deletingLastPathComponent()
            .appendingPathComponent("tools/configurator/profiles")
        loadCustomProfiles()
        load()
    }

    var sortedCustomProfileNames: [String] {
        customProfiles.keys.sorted()
    }

    func loadCustomProfiles() {
        var loaded: [String: [String: Bool]] = [:]
        if let items = try? FileManager.default.contentsOfDirectory(at: profilesDirURL, includingPropertiesForKeys: nil) {
            for url in items where url.pathExtension == "json" {
                let name = url.deletingPathExtension().lastPathComponent
                if kBuiltinProfiles.contains(name) || name == "custom" { continue }
                if let data = try? Data(contentsOf: url),
                   let parsed = try? JSONDecoder().decode(CustomProfileFile.self, from: data) {
                    var cfg: [String: Bool] = [:]
                    for opt in kOptions { cfg[opt.key] = parsed.config[opt.key] ?? false }
                    resolveDependencies(&cfg)
                    loaded[name] = cfg
                }
            }
        }
        customProfiles = loaded
    }

    func isValidProfileName(_ name: String) -> Bool {
        guard !name.isEmpty, name.count <= 48, !kBuiltinProfiles.contains(name), name != "custom" else {
            return false
        }
        let allowed = CharacterSet.alphanumerics.union(CharacterSet(charactersIn: "._-"))
        return name.unicodeScalars.allSatisfy { allowed.contains($0) }
    }

    func saveCustomProfile(name: String, description: String) -> Bool {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        guard isValidProfileName(trimmed) else {
            statusMessage = "Invalid profile name '\(trimmed)'"
            return false
        }
        do {
            try FileManager.default.createDirectory(at: profilesDirURL, withIntermediateDirectories: true)
            let desc = description.trimmingCharacters(in: .whitespacesAndNewlines)
            let payload = CustomProfileFile(
                description: desc.isEmpty ? "Custom profile '\(trimmed)'." : desc,
                config: values
            )
            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            let data = try encoder.encode(payload)
            let outURL = profilesDirURL.appendingPathComponent("\(trimmed).json")
            try data.write(to: outURL, options: .atomic)
            loadCustomProfiles()
            statusMessage = "Saved custom profile '\(trimmed)'"
            return true
        } catch {
            statusMessage = "Failed to save profile: \(error.localizedDescription)"
            return false
        }
    }

    func deleteCustomProfile(_ name: String) {
        guard !kBuiltinProfiles.contains(name), name != "custom" else { return }
        let target = profilesDirURL.appendingPathComponent("\(name).json")
        do {
            try FileManager.default.removeItem(at: target)
            loadCustomProfiles()
            statusMessage = "Deleted custom profile '\(name)'"
        } catch {
            statusMessage = "Delete failed: \(error.localizedDescription)"
        }
    }

    var detectedProfile: String {
        for name in kBuiltinProfiles {
            let preset = profileValues(name)
            if kOptions.allSatisfy({ opt in
                kOverlayKeys.contains(opt.key) || (values[opt.key] ?? false) == (preset[opt.key] ?? false)
            }) {
                return name
            }
        }
        for name in sortedCustomProfileNames {
            if let preset = customProfiles[name],
               kOptions.allSatisfy({ opt in
                   kOverlayKeys.contains(opt.key) || (values[opt.key] ?? false) == (preset[opt.key] ?? false)
               }) {
                return name
            }
        }
        return "custom"
    }

    var enabledCount: Int {
        kOptions.filter { values[$0.key] ?? false }.count
    }

    func load() {
        var d = profileValues("all")
        if let text = try? String(contentsOf: configURL, encoding: .utf8) {
            for key in kDefaultOffKeys { d[key] = false }
            for line in text.split(separator: "\n") {
                let trimmed = line.trimmingCharacters(in: .whitespaces)
                if trimmed.hasPrefix("\"") {
                    let parts = trimmed.split(separator: ":", maxSplits: 1)
                    if parts.count == 2 {
                        let key = parts[0].trimmingCharacters(in: CharacterSet(charactersIn: "\" "))
                        let valStr = parts[1].trimmingCharacters(in: CharacterSet(charactersIn: ", "))
                        if d[key] != nil {
                            d[key] = (valStr == "True")
                        }
                    }
                }
            }
            statusMessage = "Loaded \(configURL.path)"
        } else {
            statusMessage = "New config at \(configURL.path)"
        }
        values = d
        isDirty = false
    }

    func applySafetyLimits() {
        guard values["kernel_safety"] == true else { return }
        for key in kSafetyIncompatible {
            values[key] = false
        }
    }

    func applyProfile(_ name: String) {
        let overlays = kOverlayKeys.map { ($0, values[$0] ?? false) }
        if let custom = customProfiles[name] {
            values = custom
        } else {
            values = profileValues(name)
        }
        for (key, on) in overlays { values[key] = on }
        applySafetyLimits()
        isDirty = true
        statusMessage = "Applied profile '\(name)'"
    }

    func setOption(_ key: String, _ enabled: Bool) {
        values[key] = enabled
        resolveDependencies(&values)
        if !enabled, let requiredBy = kOptions.first(where: { values[$0.key] == true && $0.deps.contains(key) }) {
            statusMessage = "\(key) is required by \(requiredBy.label)"
            return
        }
        applySafetyLimits()
        statusMessage = ""
        isDirty = true
    }

    func save() {
        let prof = detectedProfile
        var lines: [String] = [
            "# DaveOS build configuration.",
            "# Edit by hand or run `python3 tools/configurator/daveos_config.py` (TUI)",
            "# or `tools/configurator/macos/DaveOSConfigurator.app` (macOS GUI).",
            "",
            "PROFILE = \"\(prof)\"",
            "",
            "CONFIG = {",
        ]
        for cat in kCategories {
            lines.append("    # \(cat)")
            for opt in kOptions where opt.category == cat {
                let v = (values[opt.key] ?? false) ? "True" : "False"
                lines.append("    \"\(opt.key)\": \(v),")
            }
            lines.append("")
        }
        if lines.last == "" { lines.removeLast() }
        lines.append("}")
        lines.append("")
        lines.append("def cfg(name):")
        let defaultOff = kDefaultOffKeys.map { "\"\($0)\"" }.joined(separator: ", ")
        lines.append("    if name in (\(defaultOff)):")
        lines.append("        return CONFIG.get(name, False)")
        lines.append("    if CONFIG.get(\"kernel_safety\", False) and name in (")
        for key in kSafetyIncompatible { lines.append("        \"\(key)\",") }
        lines.append("    ):")
        lines.append("        return False")
        lines.append("    return CONFIG.get(name, True)")
        lines.append("")

        do {
            try lines.joined(separator: "\n").write(to: configURL, atomically: true, encoding: .utf8)
            isDirty = false
            statusMessage = "Saved \(configURL.lastPathComponent) (profile: \(prof))"
        } catch {
            statusMessage = "Save failed: \(error.localizedDescription)"
        }
    }
}

struct ContentView: View {
    @ObservedObject var model: ConfigModel
    @State private var showingSaveProfileSheet = false
    @State private var newProfileName = ""
    @State private var newProfileDesc = ""

    var visibleOptions: [ConfigOption] {
        // Keep the on-disk option order stable, but show the mode first.
        searchFiltered.sorted { $0.key == "kernel_services" && $1.key != "kernel_services" }
    }

    var searchFiltered: [ConfigOption] {
        let q = model.searchText.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if q.isEmpty {
            return kOptions.filter { $0.category == model.selectedCategory }
        }
        return kOptions.filter {
            $0.label.lowercased().contains(q) ||
            $0.key.lowercased().contains(q) ||
            $0.description.lowercased().contains(q)
        }
    }

    var body: some View {
        NavigationSplitView {
            List(kCategories, id: \.self, selection: $model.selectedCategory) { cat in
                let opts = kOptions.filter { $0.category == cat }
                let on = opts.filter { model.values[$0.key] ?? false }.count
                HStack {
                    Text(cat)
                    Spacer()
                    Text("\(on)/\(opts.count)")
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(.secondary)
                }
            }
            .navigationSplitViewColumnWidth(min: 200, ideal: 230)
        } detail: {
            VStack(spacing: 0) {
                HStack(spacing: 8) {
                    Text("Profile:")
                        .fontWeight(.medium)
                    ForEach(kBuiltinProfiles, id: \.self) { p in
                        Button(p.capitalized) {
                            model.applyProfile(p)
                        }
                        .buttonStyle(.bordered)
                        .tint(model.detectedProfile == p ? .accentColor : .secondary)
                    }
                    Menu {
                        if model.sortedCustomProfileNames.isEmpty {
                            Text("No custom profiles yet")
                        } else {
                            ForEach(model.sortedCustomProfileNames, id: \.self) { cp in
                                Button(cp) {
                                    model.applyProfile(cp)
                                }
                            }
                            Divider()
                        }
                        Button("Save Current As Profile…") {
                            newProfileName = ""
                            newProfileDesc = ""
                            showingSaveProfileSheet = true
                        }
                        if !kBuiltinProfiles.contains(model.detectedProfile) && model.detectedProfile != "custom" {
                            Button("Delete '\(model.detectedProfile)'", role: .destructive) {
                                model.deleteCustomProfile(model.detectedProfile)
                            }
                        }
                    } label: {
                        Text(model.sortedCustomProfileNames.contains(model.detectedProfile)
                             ? "Custom: \(model.detectedProfile)"
                             : "Custom…")
                    }
                    .frame(maxWidth: 160)
                    Spacer()
                    TextField("Search options...", text: $model.searchText)
                        .textFieldStyle(.roundedBorder)
                        .frame(width: 180)
                }
                .padding(12)
                .sheet(isPresented: $showingSaveProfileSheet) {
                    VStack(alignment: .leading, spacing: 12) {
                        Text("Save Custom Profile")
                            .font(.headline)
                        TextField("Profile name (e.g. my-pi-rtos)", text: $newProfileName)
                            .textFieldStyle(.roundedBorder)
                        TextField("Description (optional)", text: $newProfileDesc)
                            .textFieldStyle(.roundedBorder)
                        HStack {
                            Spacer()
                            Button("Cancel") { showingSaveProfileSheet = false }
                            Button("Save") {
                                if model.saveCustomProfile(name: newProfileName, description: newProfileDesc) {
                                    showingSaveProfileSheet = false
                                }
                            }
                            .buttonStyle(.borderedProminent)
                            .disabled(newProfileName.trimmingCharacters(in: .whitespaces).isEmpty)
                        }
                    }
                    .padding(20)
                    .frame(width: 360)
                }

                Divider()

                List(visibleOptions) { opt in
                    let isMode = opt.key == "kernel_services"
                    let setting = Binding(
                        get: { model.values[opt.key] ?? false },
                        set: { model.setOption(opt.key, $0) }
                    )
                    HStack(alignment: .top, spacing: 12) {
                        if !isMode {
                            Toggle("", isOn: setting)
                                .labelsHidden()
                                .toggleStyle(.checkbox)
                                .padding(.top, 2)
                        }

                        VStack(alignment: .leading, spacing: 2) {
                            HStack(spacing: 6) {
                                Text(opt.label).fontWeight(.semibold)
                                Text(opt.key)
                                    .font(.caption.monospaced())
                                    .foregroundStyle(.secondary)
                                if isMode {
                                    Spacer()
                                    Picker(opt.label, selection: setting) {
                                        Text("Microkernel").tag(true)
                                        Text("Monolithic").tag(false)
                                    }
                                    .labelsHidden()
                                    .pickerStyle(.segmented)
                                    .frame(width: 240)
                                }
                            }
                            Text(opt.description)
                                .font(.callout)
                                .foregroundStyle(.secondary)
                            if !opt.deps.isEmpty {
                                Text("Requires: \(opt.deps.joined(separator: ", "))")
                                    .font(.caption)
                                    .foregroundStyle(.orange)
                            }
                        }
                    }
                    .padding(.vertical, 4)
                }

                Divider()

                HStack {
                    Text("\(model.enabledCount)/\(kOptions.count) enabled • Profile: \(model.detectedProfile)\(model.isDirty ? " *" : "")")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    Spacer()
                    Text(model.statusMessage)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                    Spacer()
                    Button("Revert") { model.load() }
                        .disabled(!model.isDirty)
                    Button("Save daveos_config.bzl") { model.save() }
                        .keyboardShortcut("s", modifiers: .command)
                        .buttonStyle(.borderedProminent)
                }
                .padding(10)
            }
        }
        .frame(minWidth: 820, minHeight: 540)
    }
}

final class AppDelegate: NSObject, NSApplicationDelegate {
    var window: NSWindow!
    let model = ConfigModel()

    func applicationDidFinishLaunching(_ notification: Notification) {
        let view = ContentView(model: model)
        window = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 920, height: 600),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        window.title = "DaveOS Build Configurator"
        window.center()
        window.contentView = NSHostingView(rootView: view)
        window.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }
}

let app = NSApplication.shared
app.setActivationPolicy(.regular)
let delegate = AppDelegate()
app.delegate = delegate
app.run()
