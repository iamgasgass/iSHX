//
//  ISHXTLSBridge.swift
//  iSHX
//
//  rootshell_socket_tls_connect_host for the WASM runtime, as rootshell does
//  it: Network.framework's TLS, the system trust store, SNI = the host name.
//  The program gets one end of a local socket pair; the bridge pumps the
//  other end to and from the TLS connection, so the runtime's send, recv and
//  close need nothing TLS-specific.
//

import Foundation
import Network

@_cdecl("ishx_tls_connect")
public func ishx_tls_connect(_ host: UnsafePointer<CChar>, _ port: UInt16,
                             _ rsErrno: UnsafeMutablePointer<Int32>) -> Int32 {
    ISHXTLSBridge.connect(host: String(cString: host), port: port, rsErrno: rsErrno)
}

final class ISHXTLSBridge {
    // rootshell's errno values (wasm/README.md).
    private static let ECONNREFUSED: Int32 = 14
    private static let EIO: Int32 = 29
    private static let ENOENT: Int32 = 44
    private static let ETIMEDOUT: Int32 = 73

    private let conn: NWConnection
    private let local: Int32
    private let q: DispatchQueue
    private var readSource: DispatchSourceRead?
    /// libdispatch refuses to cancel or release a suspended source.
    private var readSuspended = false
    private var closedOut = false
    private var closedIn = false
    /// Keeps each bridge alive until both directions are done.
    private static var bridges: [ObjectIdentifier: ISHXTLSBridge] = [:]
    private static let lock = NSLock()

    static func connect(host: String, port: UInt16, rsErrno: UnsafeMutablePointer<Int32>) -> Int32 {
        var pair: [Int32] = [-1, -1]
        guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else {
            rsErrno.pointee = EIO
            return -1
        }
        var one: Int32 = 1
        for fd in pair {
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
            _ = fcntl(fd, F_SETFD, FD_CLOEXEC)
        }
        guard let nwPort = NWEndpoint.Port(rawValue: port) else {
            close(pair[0]); close(pair[1])
            rsErrno.pointee = EIO
            return -1
        }
        let tls = NWProtocolTLS.Options()
        sec_protocol_options_set_tls_server_name(tls.securityProtocolOptions, host)
        let tcp = NWProtocolTCP.Options()
        tcp.noDelay = true
        tcp.connectionTimeout = 30
        let params = NWParameters(tls: tls, tcp: tcp)
        let conn = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: params)
        let q = DispatchQueue(label: "com.iamgasgass.ishx.tls")

        let ready = DispatchSemaphore(value: 0)
        var outcome: Int32? = nil
        let olock = NSLock()
        conn.stateUpdateHandler = { state in
            olock.lock(); defer { olock.unlock() }
            guard outcome == nil else { return }
            switch state {
            case .ready:
                outcome = 0
                ready.signal()
            case .failed(let e):
                outcome = errnoFor(e)
                ready.signal()
            case .waiting(let e):
                // Waiting for a path (no network, a refused port): give up
                // the way a plain connect would.
                outcome = errnoFor(e)
                ready.signal()
            default:
                break
            }
        }
        conn.start(queue: q)
        if ready.wait(timeout: .now() + 35) == .timedOut {
            conn.cancel()
            close(pair[0]); close(pair[1])
            rsErrno.pointee = ETIMEDOUT
            return -1
        }
        olock.lock(); let code = outcome ?? EIO; olock.unlock()
        guard code == 0 else {
            conn.cancel()
            close(pair[0]); close(pair[1])
            rsErrno.pointee = code
            return -1
        }
        let bridge = ISHXTLSBridge(conn: conn, local: pair[1], q: q)
        lock.lock(); bridges[ObjectIdentifier(bridge)] = bridge; lock.unlock()
        q.async { bridge.start() }
        return pair[0]
    }

    private static func errnoFor(_ e: NWError) -> Int32 {
        switch e {
        case .posix(let code):
            switch code {
            case .ECONNREFUSED: return ECONNREFUSED
            case .ETIMEDOUT: return ETIMEDOUT
            default: return EIO
            }
        case .dns: return ENOENT
        case .tls: return EIO
        default: return EIO
        }
    }

    private init(conn: NWConnection, local: Int32, q: DispatchQueue) {
        self.conn = conn
        self.local = local
        self.q = q
    }

    /// On `q`.
    private func start() {
        conn.stateUpdateHandler = { [weak self] state in
            switch state {
            case .failed, .cancelled: self?.finish()
            default: break
            }
        }
        receiveFromTLS()
        let src = DispatchSource.makeReadSource(fileDescriptor: local, queue: q)
        src.setEventHandler { [weak self] in self?.readFromProgram() }
        readSource = src
        src.resume()
    }

    /// Program → TLS.
    private func readFromProgram() {
        var buf = [UInt8](repeating: 0, count: 64 * 1024)
        let n = buf.withUnsafeMutableBytes { read(local, $0.baseAddress, $0.count) }
        if n > 0 {
            // Stop reading until TLS took these bytes: the program's sends
            // block on the socket buffer meanwhile, as rootshell's do.
            readSource?.suspend()
            readSuspended = true
            conn.send(content: Data(buf[0..<n]), completion: .contentProcessed { [weak self] err in
                guard let self else { return }
                if self.readSuspended, let src = self.readSource {
                    self.readSuspended = false
                    src.resume()
                }
                if err != nil { self.finish() }
            })
        } else if n == 0 || (errno != EAGAIN && errno != EINTR) {
            // The program closed (or shut down) its end: close TLS's write side.
            readSource?.cancel()
            readSource = nil
            closedOut = true
            conn.send(content: nil, contentContext: .finalMessage, isComplete: true,
                      completion: .contentProcessed { [weak self] _ in
                          guard let self else { return }
                          if self.closedIn { self.finish() }
                      })
        }
    }

    /// TLS → program.
    private func receiveFromTLS() {
        conn.receive(minimumIncompleteLength: 1, maximumLength: 64 * 1024) { [weak self] data, _, isComplete, error in
            guard let self else { return }
            if let data, !data.isEmpty, !self.writeAll(data) {
                self.finish()
                return
            }
            if isComplete || error != nil {
                self.closedIn = true
                shutdown(self.local, SHUT_WR)
                if self.closedOut || error != nil { self.finish() }
                return
            }
            self.receiveFromTLS()
        }
    }

    private func writeAll(_ data: Data) -> Bool {
        data.withUnsafeBytes { raw -> Bool in
            guard var p = raw.baseAddress else { return true }
            var left = raw.count
            while left > 0 {
                let n = write(local, p, left)
                if n < 0 {
                    if errno == EINTR || errno == EAGAIN { usleep(1000); continue }
                    return false
                }
                p += n
                left -= n
            }
            return true
        }
    }

    private var finished = false

    /// On `q`.
    private func finish() {
        guard !finished else { return }
        finished = true
        if readSuspended, let src = readSource {
            readSuspended = false
            src.resume()
        }
        readSource?.cancel()
        readSource = nil
        conn.stateUpdateHandler = nil
        conn.cancel()
        close(local)
        Self.lock.lock(); Self.bridges[ObjectIdentifier(self)] = nil; Self.lock.unlock()
    }
}
