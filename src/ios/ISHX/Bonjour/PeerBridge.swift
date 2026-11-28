//
//  PeerBridge.swift
//  iSHX
//
//  `minis-bonjour`: find, publish and reach Bonjour (mDNS / DNS-SD) services
//  from the Linux shell. The interface is src/shared/cli/bonjour.md, the
//  shared spec every OpenMinis platform implements; this is iSHX's iOS
//  implementation, written against that spec (Network.framework: NWBrowser,
//  NWListener + NWListener.Service, NWConnection).
//
//  Why it exists: a program in the shell only has plain sockets, and iOS
//  refuses their multicast (no multicast entitlement) and hides AWDL from
//  them. So the app does the Bonjour work and the shell gets plain TCP on
//  127.0.0.1. It is what lets siboot pair this iPhone with itself inside iSHX:
//  `minis-bonjour advertise _remotepairing-pairable-host._tcp …` makes iOS 27
//  list "Pair with siboot" under Settings › Privacy & Security › Developer Mode.
//
//  The command keeps the name `minis-bonjour` on purpose: siboot (and every
//  script written for Open Minis) calls it by that name.
//

import Foundation
import Network
import UIKit

// MARK: - Entry point (registered in ISHXOffloads.m)

@_cdecl("ishx_bonjour_main")
public func ishx_bonjour_main(_ argc: Int32,
                              _ argv: UnsafeMutablePointer<UnsafeMutablePointer<CChar>?>?,
                              _ stdinFd: Int32, _ stdoutFd: Int32, _ stderrFd: Int32) -> Int32 {
    var args: [String] = []
    if let argv {
        for i in 1..<max(Int(argc), 1) {
            if let p = argv[i] { args.append(String(cString: p)) }
        }
    }
    return PeerBridge.shared.run(args: args, stdoutFd: stdoutFd, stderrFd: stderrFd)
}

// MARK: - Bridge

final class PeerBridge {
    static let shared = PeerBridge()

    static let tool = "minis-bonjour"
    static let maxItems = 32
    static let bridgeTimeout: TimeInterval = 75

    /// Every Network.framework callback and all state live on this queue.
    private let q = DispatchQueue(label: "com.iamgasgass.ishx.peerbridge")
    private var items: [String: Item] = [:]
    private var order: [String] = []
    private var nextID = 1
    /// What the last `browse` saw, by lowercased service name: how `connect`
    /// and `resolve` reach a name without `--type`, and which peer-to-peer
    /// interface `--p2p-only` pins to.
    private var seen: [String: Seen] = [:]
    private var inBackground = false

    private init() {
        let nc = NotificationCenter.default
        nc.addObserver(forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil) { [weak self] _ in
            self?.q.async { self?.inBackground = true }
        }
        nc.addObserver(forName: UIApplication.willEnterForegroundNotification, object: nil, queue: nil) { [weak self] _ in
            self?.q.async {
                self?.inBackground = false
                self?.restartFailedOnForeground()
            }
        }
    }

    // MARK: Errors

    struct Failure: Error {
        let code: String
        let message: String
        var exit: Int32 {
            switch code {
            case "invalid_args": return 2
            case "authorization_denied", "disabled": return 3
            case "not_declared", "not_available": return 4
            default: return 1
            }
        }
        static func args(_ m: String) -> Failure { Failure(code: "invalid_args", message: m) }
        static func unavailable(_ m: String) -> Failure { Failure(code: "not_available", message: m) }
    }

    // MARK: Command line

    static let help = """
    minis-bonjour - find, publish and reach Bonjour (mDNS / DNS-SD) services

    USAGE:
      minis-bonjour types     [--category <c>]
      minis-bonjour browse    <type> [--timeout <s>] [--domain <d>] [--p2p-only]
      minis-bonjour advertise <type> <name> <port> [key=value ...]
      minis-bonjour connect   <name> [--type <type>] [--domain <d>] [--p2p-only]
      minis-bonjour connect   --host <addr> --port <n> [--p2p-only]
      minis-bonjour resolve   <name> [--type <type>] [--domain <d>] [--timeout <s>] [--p2p-only]
      minis-bonjour resolve   --host <addr> --port <n> [--timeout <s>] [--p2p-only]
      minis-bonjour list
      minis-bonjour stop      <id> | --all

    advertise publishes <type> from the app and forwards each connection to
    <port> inside the shell. connect gives a 127.0.0.1 port that reaches the
    service. iOS only allows the types iSHX declares: see `minis-bonjour types`.

    OPTIONS:
      --compact       Single-line JSON
      -q, --quiet     Print only data (or only the error)
      -h, --help      This help
    """

    struct Parsed {
        var command = "list"
        var positional: [String] = []
        var options: [String: String] = [:]
        var flags: Set<String> = []
    }

    static let valueOptions: Set<String> = ["--timeout", "--domain", "--type", "--host", "--port", "--category"]
    static let flagOptions: Set<String> = ["--p2p-only", "--all", "--compact", "-q", "--quiet", "-h", "--help"]
    static let commands = ["types", "browse", "advertise", "connect", "resolve", "list", "stop"]

    static func parse(_ args: [String]) throws -> Parsed {
        var p = Parsed()
        var commandSeen = false
        var i = 0
        while i < args.count {
            let a = args[i]
            if valueOptions.contains(a) {
                guard i + 1 < args.count else { throw Failure.args("\(a) needs a value.") }
                if p.options[a] != nil { throw Failure.args("\(a) given twice.") }
                p.options[a] = args[i + 1]
                i += 2
                continue
            }
            if flagOptions.contains(a) {
                p.flags.insert(a)
                i += 1
                continue
            }
            if a.hasPrefix("-") && a.count > 1 && !(Int(a) != nil) {
                throw Failure.args("Unknown option \(a). Options: \((valueOptions.union(flagOptions)).sorted().joined(separator: ", ")).")
            }
            if !commandSeen {
                guard commands.contains(a) else {
                    throw Failure.args("Unknown command \(a). Commands: \(commands.joined(separator: ", ")).")
                }
                p.command = a
                commandSeen = true
            } else {
                p.positional.append(a)
            }
            i += 1
        }
        return p
    }

    /// `_name._tcp` / `_name._udp`, folded to lower case, one trailing dot
    /// dropped. Longer than 15 characters is allowed (Apple's own are).
    static func normalizeType(_ raw: String) throws -> String {
        var t = raw.lowercased()
        if t.hasSuffix(".") { t.removeLast() }
        let parts = t.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 2, parts[0].hasPrefix("_"), parts[1] == "_tcp" || parts[1] == "_udp" else {
            throw Failure.args("\(raw) is not a service type: use _name._tcp or _name._udp.")
        }
        let name = parts[0].dropFirst()
        let ok = !name.isEmpty && name.count <= 62
            && name.allSatisfy { $0.isASCII && ($0.isLetter || $0.isNumber || $0 == "-") }
            && name.first != "-" && name.last != "-"
        guard ok else { throw Failure.args("\(raw): the name part must be 1–62 letters, digits or '-', not starting or ending with '-'.") }
        return t
    }

    static func parseTimeout(_ s: String?, default d: Double) throws -> Double {
        guard let s else { return d }
        guard let v = Double(s), v > 0, v <= 60 else { throw Failure.args("--timeout must be more than 0 and at most 60 seconds.") }
        return v
    }

    static func parsePort(_ s: String, what: String) throws -> UInt16 {
        guard let v = Int(s), (1...65535).contains(v) else { throw Failure.args("\(what) must be 1–65535.") }
        return UInt16(v)
    }

    // MARK: Run

    func run(args: [String], stdoutFd: Int32, stderrFd: Int32) -> Int32 {
        let compact = args.contains("--compact")
        let quiet = args.contains("-q") || args.contains("--quiet")
        if args.contains("-h") || args.contains("--help") {
            noff_emit_help(stderrFd, Self.help)
            return 0
        }
        var action = "list"
        do {
            let p = try Self.parse(args)
            action = p.command
            let data = try withBridgeTimeout { try self.execute(p) }
            noff_emit_json(stdoutFd, noff_json_envelope(Self.tool, action, data), compact, quiet)
            return 0
        } catch let f as Failure {
            if f.code == "invalid_args" { noff_emit_help(stderrFd, Self.help) }
            noff_emit_json(stdoutFd, noff_json_error(Self.tool, action, f.code, f.message), compact, quiet)
            return f.exit
        } catch {
            noff_emit_json(stdoutFd, noff_json_error(Self.tool, action, "internal_error", "\(error)"), compact, quiet)
            return 1
        }
    }

    /// Runs `body` on a helper thread and gives up after 75 s.
    private func withBridgeTimeout(_ body: @escaping () throws -> NSDictionary) throws -> NSDictionary {
        let done = DispatchSemaphore(value: 0)
        var result: Result<NSDictionary, Error> = .failure(Failure(code: "internal_error", message: "no answer"))
        let lock = NSLock()
        Thread.detachNewThread {
            let r = Result { try body() }
            lock.lock(); result = r; lock.unlock()
            done.signal()
        }
        if done.wait(timeout: .now() + Self.bridgeTimeout) == .timedOut {
            throw Failure(code: "internal_error", message: "The Bonjour bridge did not answer within 75 s. Try again; if it keeps happening, restart iSHX.")
        }
        lock.lock(); defer { lock.unlock() }
        return try result.get()
    }

    private func execute(_ p: Parsed) throws -> NSDictionary {
        switch p.command {
        case "types": return try types(p)
        case "list":
            guard p.positional.isEmpty else { throw Failure.args("list takes no arguments.") }
            return q.sync { listData() }
        case "stop": return try stop(p)
        default:
            if !Self.discoveryEnabled {
                throw Failure(code: "disabled",
                              message: "Local discovery is turned off in iSHX. Turn it on with `minis-config set network.bonjourEnabled true`, or in Settings.")
            }
            switch p.command {
            case "browse": return try browse(p)
            case "advertise": return try advertise(p)
            case "connect": return try connect(p)
            case "resolve": return try resolve(p)
            default: throw Failure.args("Unknown command \(p.command).")
            }
        }
    }

    /// Settings › Network › Local Discovery; on by default.
    static var discoveryEnabled: Bool {
        UserDefaults.standard.object(forKey: "network.bonjourEnabled") as? Bool ?? true
    }

    // MARK: types

    static let typeCatalog: [(type: String, category: String, description: String)] = [
        ("_ictrl._tcp", "remote-control", "iCtrl remote control (another iPhone or iPad running the iCtrl host)"),
        ("_remotepairing-pairable-host._tcp", "apple-devices", "A host iOS can pair with: Settings › Developer Mode › Pair with … (siboot, Xcode)"),
        ("_remotepairing._tcp", "apple-devices", "Apple devices offering remote pairing (RemoteXPC over the network)"),
        ("_remoted._tcp", "apple-devices", "Apple remote device services (remoted)"),
        ("_hap._tcp", "smart-home", "HomeKit accessories (HAP over IP)"),
        ("_matter._tcp", "smart-home", "Matter devices, operational"),
        ("_matterc._udp", "smart-home", "Matter devices waiting to be commissioned (browse only)"),
        ("_hue._tcp", "smart-home", "Philips Hue bridges"),
        ("_airplay._tcp", "media", "AirPlay receivers (Apple TV, speakers, Macs)"),
        ("_googlecast._tcp", "media", "Google Cast receivers (Chromecast, Nest, Android TV)"),
        ("_raop._tcp", "media", "AirPlay audio receivers (RAOP)"),
        ("_spotify-connect._tcp", "media", "Spotify Connect speakers"),
        ("_daap._tcp", "media", "Music sharing (DAAP)"),
        ("_dpap._tcp", "media", "Photo sharing (DPAP)"),
        ("_companion-link._tcp", "media", "Apple companion link (Apple TV remote, Continuity)"),
        ("_ipp._tcp", "printing", "Printers (IPP)"),
        ("_ipps._tcp", "printing", "Printers (IPP over TLS)"),
        ("_printer._tcp", "printing", "Printers (LPD)"),
        ("_uscan._tcp", "printing", "Scanners (eSCL)"),
        ("_scanner._tcp", "printing", "Scanners"),
        ("_smb._tcp", "file-sharing", "SMB file servers (Windows, macOS, NAS)"),
        ("_afpovertcp._tcp", "file-sharing", "AFP file servers"),
        ("_nfs._tcp", "file-sharing", "NFS servers"),
        ("_webdav._tcp", "file-sharing", "WebDAV servers"),
        ("_http._tcp", "general", "Web servers and device pages"),
        ("_https._tcp", "general", "Web servers over TLS"),
        ("_ssh._tcp", "general", "SSH servers"),
        ("_sftp-ssh._tcp", "general", "SFTP servers"),
        ("_workstation._tcp", "general", "Workstations announcing themselves"),
    ]
    static var categories: [String] {
        var out: [String] = []
        for e in typeCatalog where !out.contains(e.category) { out.append(e.category) }
        return out + ["other"]
    }

    /// Info.plist NSBonjourServices, normalised, in declaration order.
    static let declaredTypes: [String] = {
        let raw = Bundle.main.object(forInfoDictionaryKey: "NSBonjourServices") as? [String] ?? []
        var out: [String] = []
        for t in raw {
            let n = (try? normalizeType(t)) ?? t.lowercased()
            if !out.contains(n) { out.append(n) }
        }
        return out
    }()

    static func requireDeclared(_ type: String) throws {
        guard declaredTypes.contains(type) else {
            throw Failure(code: "not_declared",
                          message: "iOS only lets iSHX use the Bonjour types its Info.plist declares (NSBonjourServices), and \(type) is not one of them. See `minis-bonjour types`; adding one needs a new iSHX build.")
        }
    }

    private func types(_ p: Parsed) throws -> NSDictionary {
        guard p.positional.isEmpty else { throw Failure.args("types takes no arguments.") }
        let category = p.options["--category"]?.lowercased()
        if let category, !Self.categories.contains(category) {
            throw Failure.args("Unknown category \(category). Categories: \(Self.categories.joined(separator: ", ")).")
        }
        var entries: [[String: Any]] = []
        for t in Self.declaredTypes {
            let row = Self.typeCatalog.first { $0.type == t }
            let cat = row?.category ?? "other"
            if let category, cat != category { continue }
            entries.append(["type": t, "category": cat, "description": row?.description ?? "", "declared": true])
        }
        var data: [String: Any] = [
            "types": entries.map { $0["type"] as! String },
            "source": "Info.plist NSBonjourServices",
            "restricted": true,
            "entries": entries,
        ]
        if let category { data["category"] = category }
        return data as NSDictionary
    }

    // MARK: Interfaces

    static func interfaceInfo(_ i: NWInterface) -> [String: Any] {
        let type: String
        switch i.type {
        case .wifi: type = "wifi"
        case .wiredEthernet: type = "wired"
        case .cellular: type = "cellular"
        case .loopback: type = "loopback"
        case .other: type = "other"
        @unknown default: type = "unknown"
        }
        return ["name": i.name, "type": type, "peer_to_peer": isPeerToPeer(i)]
    }

    /// AWDL / NAN: the only interfaces that count as a peer-to-peer link.
    static func isPeerToPeer(_ i: NWInterface) -> Bool {
        i.name.hasPrefix("awdl") || i.name.hasPrefix("llw")
    }

    struct Seen {
        let name: String
        let type: String
        let domain: String
        var interfaces: [NWInterface]
    }

    // MARK: browse

    private func browse(_ p: Parsed) throws -> NSDictionary {
        guard p.positional.count == 1 else { throw Failure.args("browse needs exactly one <type>.") }
        let type = try Self.normalizeType(p.positional[0])
        try Self.requireDeclared(type)
        let timeout = try Self.parseTimeout(p.options["--timeout"], default: 3)
        let domain = p.options["--domain"] ?? "local."
        let p2p = p.flags.contains("--p2p-only")

        let params = NWParameters()
        params.includePeerToPeer = true
        let browser = NWBrowser(for: .bonjourWithTXTRecord(type: type, domain: domain), using: params)
        var failure: Failure?
        var warning: String?
        var latest: Set<NWBrowser.Result> = []
        let lock = NSLock()
        browser.stateUpdateHandler = { state in
            lock.lock(); defer { lock.unlock() }
            switch state {
            case .failed(let e): failure = Self.mapError(e, type: type)
            case .waiting(let e):
                if let f = Self.mapError(e, type: type), f.code == "authorization_denied" || f.code == "not_declared" {
                    failure = f
                } else {
                    warning = "browser reported: \(e)"
                }
            default: break
            }
        }
        browser.browseResultsChangedHandler = { results, _ in
            lock.lock(); latest = results; lock.unlock()
        }
        let started = Date()
        browser.start(queue: q)
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            lock.lock(); let f = failure; lock.unlock()
            if f != nil { break }
            Thread.sleep(forTimeInterval: 0.05)
        }
        browser.cancel()
        lock.lock()
        let results = latest
        let f = failure
        let w = warning
        lock.unlock()
        if let f { throw f }

        var services: [[String: Any]] = []
        var seenNow: [String: Seen] = [:]
        for r in results {
            guard case let .service(name, rtype, rdomain, _) = r.endpoint else { continue }
            let ifs = Array(r.interfaces)
            if p2p && !ifs.contains(where: Self.isPeerToPeer) { continue }
            var txt: [String: String] = [:]
            if case let .bonjour(record) = r.metadata { txt = record.dictionary }
            services.append([
                "name": name, "type": rtype, "domain": rdomain,
                "txt": txt,
                "interfaces": ifs.map(Self.interfaceInfo),
            ])
            let key = name.lowercased()
            if var s = seenNow[key] {
                s.interfaces += ifs
                seenNow[key] = s
            } else {
                seenNow[key] = Seen(name: name, type: type, domain: rdomain, interfaces: ifs)
            }
        }
        services.sort { ($0["name"] as! String).localizedStandardCompare($1["name"] as! String) == .orderedAscending }
        q.sync { for (k, v) in seenNow { seen[k] = v } }

        var data: [String: Any] = [
            "type": type, "domain": domain, "count": services.count, "p2p_only": p2p,
            "waited_seconds": (Date().timeIntervalSince(started) * 10).rounded() / 10,
            "services": services,
        ]
        if let w { data["warning"] = w }
        return data as NSDictionary
    }

    static func mapError(_ e: NWError, type: String) -> Failure? {
        if case let .dns(code) = e {
            switch Int(code) {
            case -65570: // kDNSServiceErr_PolicyDenied
                return Failure(code: "authorization_denied",
                               message: "iOS refused local network access. Turn it on in Settings › Privacy & Security › Local Network › iSHX, then try again.")
            case -65555: // kDNSServiceErr_NoAuth
                return Failure(code: "not_declared", message: "iOS refused \(type): it is not declared in iSHX's NSBonjourServices.")
            default:
                return Failure.unavailable("Bonjour error \(code): \(e)")
            }
        }
        return Failure.unavailable("\(e)")
    }

    // MARK: Items (advertise / connect)

    enum Target {
        case service(name: String, type: String, domain: String, interface: NWInterface?)
        case host(String, UInt16)

        var info: [String: Any] {
            switch self {
            case let .service(name, type, domain, _): return ["service": name, "type": type, "domain": domain]
            case let .host(h, port): return ["host": h, "port": Int(port)]
            }
        }

        var endpoint: NWEndpoint {
            switch self {
            case let .service(name, type, domain, _): return .service(name: name, type: type, domain: domain, interface: nil)
            case let .host(h, port): return .hostPort(host: NWEndpoint.Host(h), port: NWEndpoint.Port(rawValue: port)!)
            }
        }

        var interface: NWInterface? {
            if case let .service(_, _, _, i) = self { return i }
            return nil
        }
    }

    final class Item {
        let id: String
        let kind: String
        // advertise
        var type = ""
        var name = ""
        var requestedName = ""
        var guestPort: UInt16 = 0
        var txt: [String: String] = [:]
        // connect
        var target: Target?
        var p2p = false
        var lastPath: [String: Any]?

        var listener: NWListener?
        var listenerPort: UInt16?
        var state = "starting"
        var failedReason: String?
        var restartsOnForeground = false
        var warning: String?
        var accepted = 0
        var open = 0
        var failedConnections = 0
        var confirmed = false
        var connections: [ObjectIdentifier: NWConnection] = [:]

        init(id: String, kind: String) { self.id = id; self.kind = kind }

        func dict() -> [String: Any] {
            var d: [String: Any] = [
                "id": id, "kind": kind, "state": state,
                "accepted": accepted, "open_connections": open, "failed_connections": failedConnections,
            ]
            if kind == "advertise" {
                d["type"] = type
                d["name"] = name
                d["requested_name"] = requestedName
                d["guest_port"] = Int(guestPort)
                d["txt"] = txt
            } else {
                if let target { d["target"] = target.info }
                d["p2p_only"] = p2p
                if let listenerPort {
                    d["address"] = "127.0.0.1:\(listenerPort)"
                    d["local_port"] = Int(listenerPort)
                }
                if let lastPath { d["last_path"] = lastPath }
            }
            if kind == "advertise", let listenerPort, state != "failed" { d["listener_port"] = Int(listenerPort) }
            if let warning { d["warning"] = warning }
            if state == "failed" {
                d["failed_reason"] = failedReason ?? "unknown"
                d["restarts_on_foreground"] = restartsOnForeground
            }
            return d
        }
    }

    private func newID(_ prefix: String) -> String {
        defer { nextID += 1 }
        return "\(prefix)-\(nextID)"
    }

    private func openCount() -> Int {
        items.values.filter { $0.state != "stopped" && $0.state != "failed" }.count
    }

    /// Pipe two connections into each other until either side ends.
    private func pipe(_ a: NWConnection, _ b: NWConnection, item: Item, done: @escaping () -> Void) {
        var finished = false
        let finish = { [weak self] in
            guard !finished else { return }
            finished = true
            a.cancel()
            b.cancel()
            self?.q.async { done() }
        }
        func pump(_ from: NWConnection, _ to: NWConnection) {
            from.receive(minimumIncompleteLength: 1, maximumLength: 64 * 1024) { data, _, isComplete, error in
                if let data, !data.isEmpty {
                    to.send(content: data, completion: .contentProcessed { err in
                        if err != nil { finish(); return }
                        if isComplete {
                            to.send(content: nil, contentContext: .finalMessage, isComplete: true, completion: .idempotent)
                            finish()
                        } else {
                            pump(from, to)
                        }
                    })
                } else if isComplete || error != nil {
                    finish()
                } else {
                    pump(from, to)
                }
            }
        }
        pump(a, b)
        pump(b, a)
    }

    /// Accept a connection on an item's listener and pipe it to `upstream`.
    private func accept(_ incoming: NWConnection, item: Item, upstream: NWConnection) {
        item.accepted += 1
        var upReady = false, inReady = false
        var failed = false
        let fail = { [weak self] in
            guard !failed else { return }
            failed = true
            item.failedConnections += 1
            incoming.cancel()
            upstream.cancel()
            _ = self
        }
        let maybeStart = { [weak self] in
            guard let self, upReady, inReady, !failed else { return }
            item.open += 1
            if item.kind == "connect" { item.lastPath = Self.pathInfo(upstream) }
            self.pipe(incoming, upstream, item: item) { item.open -= 1 }
        }
        incoming.stateUpdateHandler = { s in
            switch s {
            case .ready: inReady = true; maybeStart()
            case .failed, .cancelled: if !(upReady && inReady) { fail() }
            default: break
            }
        }
        upstream.stateUpdateHandler = { s in
            switch s {
            case .ready: upReady = true; maybeStart()
            case .failed, .cancelled: if !(upReady && inReady) { fail() }
            case .waiting: if !upReady { fail() }
            default: break
            }
        }
        incoming.start(queue: q)
        upstream.start(queue: q)
    }

    // MARK: advertise

    private func advertise(_ p: Parsed) throws -> NSDictionary {
        guard p.positional.count >= 3 else { throw Failure.args("advertise needs <type> <name> <port> [key=value ...].") }
        if p.flags.contains("--p2p-only") {
            throw Failure.args("advertise --p2p-only is not possible: a published service is offered on every link.")
        }
        let type = try Self.normalizeType(p.positional[0])
        guard type.hasSuffix("._tcp") else { throw Failure.args("advertise forwards TCP only; \(type) is UDP.") }
        try Self.requireDeclared(type)
        let name = p.positional[1]
        guard !name.isEmpty, name.utf8.count <= 63 else { throw Failure.args("<name> must be 1–63 bytes of UTF-8.") }
        let port = try Self.parsePort(p.positional[2], what: "<port>")
        var txt: [String: String] = [:]
        for entry in p.positional.dropFirst(3) {
            let (k, v): (String, String)
            if let eq = entry.firstIndex(of: "=") {
                k = String(entry[..<eq]); v = String(entry[entry.index(after: eq)...])
            } else {
                k = entry; v = ""
            }
            let printable = k.unicodeScalars.allSatisfy { scalar in scalar.value > 0x20 && scalar.value < 0x7f && scalar != "=" }
            guard !k.isEmpty, printable else {
                throw Failure.args("TXT key \(k) must be printable ASCII without '='.")
            }
            guard entry.utf8.count <= 255 else { throw Failure.args("TXT entry \(k) is longer than 255 bytes.") }
            guard txt[k] == nil else { throw Failure.args("TXT key \(k) given twice.") }
            txt[k] = v
        }

        let item: Item = try q.sync {
            guard openCount() < Self.maxItems else { throw Failure.unavailable("At most \(Self.maxItems) items can be open; stop one first.") }
            let it = Item(id: newID("adv"), kind: "advertise")
            it.type = type
            it.name = name
            it.requestedName = name
            it.guestPort = port
            it.txt = txt
            items[it.id] = it
            order.append(it.id)
            return it
        }
        let ready = DispatchSemaphore(value: 0)
        q.sync { startAdvertListener(item, signal: ready) }
        _ = ready.wait(timeout: .now() + 8)
        return q.sync {
            if !item.confirmed && item.state != "failed" {
                item.warning = "The registration was not confirmed within 8 s. It may still appear; check `minis-bonjour list`."
            }
            return item.dict() as NSDictionary
        }
    }

    /// On `q`.
    private func startAdvertListener(_ item: Item, signal: DispatchSemaphore?) {
        let params = NWParameters.tcp
        params.includePeerToPeer = true
        let listener: NWListener
        do {
            listener = try NWListener(using: params)
        } catch {
            item.state = "failed"
            item.failedReason = "iOS could not start a listener: \(error)"
            item.restartsOnForeground = true
            signal?.signal()
            return
        }
        var record = NWTXTRecord()
        for (k, v) in item.txt { record[k] = v }
        listener.service = NWListener.Service(name: item.requestedName, type: item.type, domain: nil, txtRecord: record)
        var signalled = false
        let fire = { if !signalled { signalled = true; signal?.signal() } }
        listener.serviceRegistrationUpdateHandler = { change in
            if case let .add(endpoint) = change, case let .service(name, _, _, _) = endpoint {
                item.name = name
                item.confirmed = true
                if item.state == "starting" { item.state = "ready" }
                fire()
            }
        }
        listener.stateUpdateHandler = { [weak self] state in
            switch state {
            case .ready:
                item.listenerPort = listener.port?.rawValue
                if item.confirmed { item.state = "ready" }
            case .failed(let e), .waiting(let e):
                let f = Self.mapError(e, type: item.type)
                item.state = "failed"
                item.failedReason = f?.message ?? "\(e)"
                item.restartsOnForeground = f?.code != "not_declared" && f?.code != "authorization_denied"
                if self?.inBackground == true {
                    item.failedReason = (item.failedReason ?? "") + " (iSHX was in the background; it publishes again when it comes back.)"
                }
                listener.cancel()
                item.listener = nil
                item.listenerPort = nil
                fire()
            case .cancelled:
                fire()
            default: break
            }
        }
        listener.newConnectionHandler = { [weak self] conn in
            guard let self else { conn.cancel(); return }
            let up = NWConnection(host: "127.0.0.1", port: NWEndpoint.Port(rawValue: item.guestPort)!, using: .tcp)
            self.accept(conn, item: item, upstream: up)
        }
        item.listener = listener
        item.state = "starting"
        item.confirmed = false
        listener.start(queue: q)
    }

    // MARK: connect

    private func target(from p: Parsed, verb: String) throws -> Target {
        let host = p.options["--host"], portS = p.options["--port"]
        if host != nil || portS != nil {
            guard p.positional.isEmpty else { throw Failure.args("\(verb): give a service name or --host/--port, not both.") }
            guard let host, let portS else { throw Failure.args("\(verb): --host and --port go together.") }
            let port = try Self.parsePort(portS, what: "--port")
            return .host(host, port)
        }
        guard p.positional.count == 1 else { throw Failure.args("\(verb) needs one service <name>, or --host and --port.") }
        let name = p.positional[0]
        let domain = p.options["--domain"] ?? "local."
        let p2p = p.flags.contains("--p2p-only")
        let known = q.sync { seen[name.lowercased()] }
        let type: String
        if let t = p.options["--type"] {
            type = try Self.normalizeType(t)
        } else if let known {
            type = known.type
        } else {
            throw Failure.args("\(name) has not been seen by a browse in this app run. Run `minis-bonjour browse <type>` first, or pass --type.")
        }
        guard type.hasSuffix("._tcp") else { throw Failure.args("\(verb) forwards TCP only; \(type) is UDP.") }
        try Self.requireDeclared(type)
        var iface: NWInterface?
        if p2p {
            iface = known?.interfaces.first(where: Self.isPeerToPeer)
            guard iface != nil else {
                throw Failure.unavailable("No peer-to-peer (AWDL) link to \(name) has been seen. Run `minis-bonjour browse \(type) --p2p-only` first.")
            }
        }
        return .service(name: known?.name ?? name, type: type, domain: known?.domain ?? domain, interface: iface)
    }

    static func parameters(for target: Target, p2p: Bool) -> NWParameters {
        let params = NWParameters.tcp
        params.includePeerToPeer = true
        // --p2p-only pins the interface the last browse saw on a peer-to-peer
        // link; never a fallback to Wi-Fi infrastructure.
        if p2p, let i = target.interface {
            params.requiredInterface = i
        }
        return params
    }

    private func connect(_ p: Parsed) throws -> NSDictionary {
        let target = try self.target(from: p, verb: "connect")
        let p2p = p.flags.contains("--p2p-only")
        if p2p, case .host = target {
            // An address alone carries no peer-to-peer interface to pin to.
            let hasScope = p.options["--host"]?.contains("%awdl") == true || p.options["--host"]?.contains("%llw") == true
            guard hasScope else {
                throw Failure.unavailable("--p2p-only with --host needs an AWDL address (fe80::…%awdl0) seen by a browse.")
            }
        }
        let item: Item = try q.sync {
            guard openCount() < Self.maxItems else { throw Failure.unavailable("At most \(Self.maxItems) items can be open; stop one first.") }
            let it = Item(id: newID("fwd"), kind: "connect")
            it.target = target
            it.p2p = p2p
            items[it.id] = it
            order.append(it.id)
            return it
        }
        let ready = DispatchSemaphore(value: 0)
        q.sync { startForwardListener(item, signal: ready) }
        _ = ready.wait(timeout: .now() + 8)
        return q.sync { item.dict() as NSDictionary }
    }

    /// On `q`. A loopback listener; a forward comes back on the same port
    /// after suspension when it can.
    private func startForwardListener(_ item: Item, signal: DispatchSemaphore?) {
        let params = NWParameters.tcp
        params.requiredLocalEndpoint = .hostPort(host: "127.0.0.1",
                                                  port: item.listenerPort.flatMap { NWEndpoint.Port(rawValue: $0) } ?? .any)
        params.allowLocalEndpointReuse = true
        let listener: NWListener
        do {
            listener = try NWListener(using: params)
        } catch {
            item.state = "failed"
            item.failedReason = "iOS could not start a listener: \(error)"
            item.restartsOnForeground = true
            signal?.signal()
            return
        }
        var signalled = false
        let fire = { if !signalled { signalled = true; signal?.signal() } }
        listener.stateUpdateHandler = { state in
            switch state {
            case .ready:
                item.listenerPort = listener.port?.rawValue
                item.state = "ready"
                fire()
            case .failed(let e):
                item.state = "failed"
                item.failedReason = "\(e)"
                item.restartsOnForeground = true
                listener.cancel()
                item.listener = nil
                fire()
            default: break
            }
        }
        listener.newConnectionHandler = { [weak self] conn in
            guard let self, let target = item.target else { conn.cancel(); return }
            let up = NWConnection(to: target.endpoint, using: Self.parameters(for: target, p2p: item.p2p))
            self.accept(conn, item: item, upstream: up)
        }
        item.listener = listener
        item.state = "starting"
        listener.start(queue: q)
    }

    // MARK: resolve

    static func pathInfo(_ c: NWConnection) -> [String: Any] {
        var d: [String: Any] = [:]
        if let path = c.currentPath {
            if let r = path.remoteEndpoint { d["remote"] = "\(r)" }
            if let l = path.localEndpoint { d["local"] = "\(l)" }
            let ifs = path.availableInterfaces
            let used = ifs.first { path.usesInterfaceType($0.type) && ($0.type != .other || isPeerToPeer($0)) } ?? ifs.first
            if let used {
                d["interface"] = used.name
                d["uses_peer_to_peer"] = isPeerToPeer(used)
            } else {
                d["uses_peer_to_peer"] = false
            }
            d["interfaces"] = ifs.map(interfaceInfo)
        }
        return d
    }

    private func resolve(_ p: Parsed) throws -> NSDictionary {
        let target = try self.target(from: p, verb: "resolve")
        let timeout = try Self.parseTimeout(p.options["--timeout"], default: 5)
        let p2p = p.flags.contains("--p2p-only")
        let conn = NWConnection(to: target.endpoint, using: Self.parameters(for: target, p2p: p2p))
        let done = DispatchSemaphore(value: 0)
        var outcome: Result<[String: Any], Failure>?
        let lock = NSLock()
        let started = Date()
        conn.stateUpdateHandler = { state in
            lock.lock(); defer { lock.unlock() }
            guard outcome == nil else { return }
            switch state {
            case .ready:
                outcome = .success(Self.pathInfo(conn))
                done.signal()
            case .failed(let e):
                outcome = .failure(Self.mapError(e, type: "") ?? Failure.unavailable("\(e)"))
                done.signal()
            case .waiting(let e):
                if let f = Self.mapError(e, type: ""), f.code == "authorization_denied" {
                    outcome = .failure(f)
                    done.signal()
                }
            default: break
            }
        }
        conn.start(queue: q)
        let timedOut = done.wait(timeout: .now() + timeout) == .timedOut
        conn.cancel()
        lock.lock(); let o = outcome; lock.unlock()
        if timedOut || o == nil {
            throw Failure.unavailable("The connection did not open within \(Int(timeout)) s.")
        }
        switch o! {
        case .failure(let f): throw f
        case .success(let path):
            if p2p, path["uses_peer_to_peer"] as? Bool != true {
                throw Failure.unavailable("The connection did not use a peer-to-peer link.")
            }
            return [
                "target": target.info, "connected": true, "p2p_only": p2p,
                "seconds": (Date().timeIntervalSince(started) * 100).rounded() / 100,
                "path": path,
            ] as NSDictionary
        }
    }

    // MARK: list / stop

    /// On `q`.
    private func listData() -> NSDictionary {
        let live = order.compactMap { items[$0] }.filter { $0.state != "stopped" }
        return [
            "advertisements": live.filter { $0.kind == "advertise" }.map { $0.dict() },
            "forwards": live.filter { $0.kind == "connect" }.map { $0.dict() },
            "declared_types": Self.declaredTypes,
            "app_in_background": inBackground,
        ] as NSDictionary
    }

    private func stop(_ p: Parsed) throws -> NSDictionary {
        let all = p.flags.contains("--all")
        guard all != (p.positional.count == 1), p.positional.count <= 1 else {
            throw Failure.args("stop needs one <id>, or --all.")
        }
        return try q.sync {
            let ids: [String]
            if all {
                ids = order.filter { id in items[id].map { item in item.state != "stopped" } ?? false }
            } else {
                let id = p.positional[0]
                guard let it = items[id], it.state != "stopped" else {
                    throw Failure.args("No open item \(id). See `minis-bonjour list`.")
                }
                ids = [it.id]
            }
            for id in ids { close(id) }
            return ["stopped": ids, "count": ids.count] as NSDictionary
        }
    }

    /// On `q`.
    private func close(_ id: String) {
        guard let it = items[id] else { return }
        it.listener?.cancel()
        it.listener = nil
        it.state = "stopped"
        items[id] = nil
        order.removeAll { $0 == id }
    }

    /// Turning local discovery off closes every open item (bonjour.md §2.1).
    func closeAll() {
        q.async { for id in self.order { self.close(id) } }
    }

    /// On `q`. iOS withdraws listeners while the app is suspended; bring the
    /// failed ones back.
    private func restartFailedOnForeground() {
        for id in order {
            guard let it = items[id], it.state == "failed", it.restartsOnForeground else { continue }
            it.failedReason = nil
            it.warning = nil
            if it.kind == "advertise" {
                startAdvertListener(it, signal: nil)
            } else {
                startForwardListener(it, signal: nil)
            }
        }
    }
}
