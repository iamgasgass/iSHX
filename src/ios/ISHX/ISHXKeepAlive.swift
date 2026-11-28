//
//  ISHXKeepAlive.swift
//  iSHX
//
//  Keeps iSHX running in the background while a shell program needs it to,
//  the way rootshell's Location Diary Mode does for siboot-pair: pairing
//  happens in Settings, with iSHX in the background, and iOS suspends an app
//  in the background within seconds. Silent audio, mixed with whatever else
//  plays, is what the app's `audio` background mode allows.
//
//  Reference-counted: begin() / end() pairs from any thread.
//

import AVFoundation
import Foundation

@objc public final class ISHXKeepAlive: NSObject {
    private static let lock = NSLock()
    private static var count = 0
    private static var player: AVAudioPlayer?

    @objc public static func begin() {
        lock.lock()
        count += 1
        let first = count == 1
        lock.unlock()
        if first { DispatchQueue.main.async { start() } }
    }

    @objc public static func end() {
        lock.lock()
        count = max(0, count - 1)
        let last = count == 0
        lock.unlock()
        if last { DispatchQueue.main.async { stop() } }
    }

    private static func start() {
        lock.lock(); let wanted = count > 0; lock.unlock()
        guard wanted, player == nil else { return }
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
            try session.setActive(true)
            let p = try AVAudioPlayer(data: silentWAV())
            p.numberOfLoops = -1
            p.volume = 0
            p.prepareToPlay()
            p.play()
            player = p
        } catch {
            NSLog("iSHX: keep-alive audio failed: \(error)")
        }
    }

    private static func stop() {
        lock.lock(); let wanted = count > 0; lock.unlock()
        guard !wanted, let p = player else { return }
        p.stop()
        player = nil
        // Leave the session as it is: the app's own background keep-alive
        // (BackgroundKeepAliveManager) may be using it.
    }

    /// One second of 8 kHz, 16-bit mono silence.
    private static func silentWAV() -> Data {
        let rate: UInt32 = 8000
        let samples = Int(rate)
        let dataBytes = UInt32(samples * 2)
        var d = Data()
        func u32(_ v: UInt32) { var x = v.littleEndian; d.append(Data(bytes: &x, count: 4)) }
        func u16(_ v: UInt16) { var x = v.littleEndian; d.append(Data(bytes: &x, count: 2)) }
        d.append(contentsOf: Array("RIFF".utf8)); u32(36 + dataBytes)
        d.append(contentsOf: Array("WAVE".utf8))
        d.append(contentsOf: Array("fmt ".utf8)); u32(16); u16(1); u16(1); u32(rate); u32(rate * 2); u16(2); u16(16)
        d.append(contentsOf: Array("data".utf8)); u32(dataBytes)
        d.append(Data(count: Int(dataBytes)))
        return d
    }
}
