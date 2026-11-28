import Foundation

/// Reads and writes PendingShare data to the App Group shared container.
/// Compiled into both the main app target and the Share Extension target.
enum SharedContainerStore {
    /// The App Group iSHX asks for in its entitlements.
    static let defaultAppGroupID = "group.com.iamgasgass.ishx"

    /// The App Group this install actually has. Sideloaders sign iSHX with
    /// the user's own team and often rename the group (AltStore, SideStore
    /// and isideload append the team ID), so the literal above is only the
    /// first guess: see `ISHXAppGroup`. Falls back to the default when the
    /// app has no group at all, so `UserDefaults(suiteName:)` still works.
    static let appGroupID: String = ISHXAppGroup.resolvedID ?? defaultAppGroupID

    /// The shared container, or a folder in the app's own container when the
    /// signature carries no App Group (a free-account install without one).
    /// Never nil, so nothing that stores chats, memory or skills can crash.
    static var containerURL: URL { ISHXAppGroup.containerURL }

    private static let pendingShareKey = "pendingShare"

    static var sharedDefaults: UserDefaults? {
        ISHXAppGroup.resolvedID.flatMap { UserDefaults(suiteName: $0) } ?? .standard
    }

    /// Directory in the shared container for transferring attachment files.
    static var sharedFileDirectory: URL? {
        containerURL.appendingPathComponent("ShareExtension", isDirectory: true)
    }

    // MARK: - Write (called by Share Extension)

    static func savePendingShare(_ share: PendingShare) {
        guard let defaults = sharedDefaults else { return }
        let encoder = JSONEncoder()
        encoder.dateEncodingStrategy = .iso8601
        if let data = try? encoder.encode(share) {
            defaults.set(data, forKey: pendingShareKey)
            defaults.synchronize()
        }
    }

    // MARK: - Read & Consume (called by main app)

    static func loadPendingShare() -> PendingShare? {
        guard let defaults = sharedDefaults,
              let data = defaults.data(forKey: pendingShareKey) else { return nil }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        return try? decoder.decode(PendingShare.self, from: data)
    }

    static func clearPendingShare() {
        sharedDefaults?.removeObject(forKey: pendingShareKey)
        sharedDefaults?.synchronize()
    }

    /// Remove all files from the shared transfer directory.
    static func cleanSharedFiles() {
        guard let dir = sharedFileDirectory else { return }
        let fm = FileManager.default
        if let files = try? fm.contentsOfDirectory(at: dir, includingPropertiesForKeys: nil) {
            for file in files {
                try? fm.removeItem(at: file)
            }
        }
    }
}

/// Finds the App Group this copy of iSHX was signed with.
///
/// Candidates, in order: the groups the provisioning profile grants
/// (`embedded.mobileprovision`, present in every sideloaded install), the
/// `ALTAppGroups` key AltStore and SideStore rewrite in Info.plist, and the
/// default ID. The first one iOS hands a container for wins. `nil` when none
/// does: the app then keeps its "shared" files in its own Application Support.
enum ISHXAppGroup {
    static let resolvedID: String? = {
        let fm = FileManager.default
        for id in candidates() where fm.containerURL(forSecurityApplicationGroupIdentifier: id) != nil {
            return id
        }
        return nil
    }()

    static let containerURL: URL = {
        let fm = FileManager.default
        if let id = resolvedID, let url = fm.containerURL(forSecurityApplicationGroupIdentifier: id) {
            return url
        }
        let base = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? URL(fileURLWithPath: NSTemporaryDirectory(), isDirectory: true)
        let url = base.appendingPathComponent("ISHXAppGroup", isDirectory: true)
        try? fm.createDirectory(at: url, withIntermediateDirectories: true)
        return url
    }()

    static func candidates() -> [String] {
        var out: [String] = []
        func add(_ ids: [String]) {
            // Prefer groups that are iSHX's own, keep the profile's order otherwise.
            let mine = ids.filter { $0.lowercased().contains("ishx") }
            for id in mine + ids where id.hasPrefix("group.") && !out.contains(id) { out.append(id) }
        }
        add(profileAppGroups())
        add(Bundle.main.object(forInfoDictionaryKey: "ALTAppGroups") as? [String] ?? [])
        add([SharedContainerStore.defaultAppGroupID])
        return out
    }

    /// `com.apple.security.application-groups` from the embedded provisioning
    /// profile. The profile is a CMS envelope around a plain XML plist, so the
    /// plist is cut out by its delimiters rather than verified.
    static func profileAppGroups() -> [String] {
        guard let url = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision"),
              let data = try? Data(contentsOf: url),
              let start = data.range(of: Data("<?xml".utf8)),
              let end = data.range(of: Data("</plist>".utf8), in: start.lowerBound..<data.endIndex)
        else { return [] }
        let plistData = data.subdata(in: start.lowerBound..<end.upperBound)
        guard let plist = try? PropertyListSerialization.propertyList(from: plistData, format: nil) as? [String: Any],
              let entitlements = plist["Entitlements"] as? [String: Any]
        else { return [] }
        return entitlements["com.apple.security.application-groups"] as? [String] ?? []
    }

    /// Entitlements the provisioning profile grants, or nil when there is no
    /// profile (a build run from Xcode or TrollStore). `ISHXCapabilities` reads it.
    static let profileEntitlements: [String: Any]? = {
        guard let url = Bundle.main.url(forResource: "embedded", withExtension: "mobileprovision"),
              let data = try? Data(contentsOf: url),
              let start = data.range(of: Data("<?xml".utf8)),
              let end = data.range(of: Data("</plist>".utf8), in: start.lowerBound..<data.endIndex),
              let plist = try? PropertyListSerialization.propertyList(
                  from: data.subdata(in: start.lowerBound..<end.upperBound), format: nil) as? [String: Any]
        else { return nil }
        return plist["Entitlements"] as? [String: Any]
    }()
}

/// What this install of iSHX may use. A free Apple account cannot sign
/// iCloud (CloudKit), so the sync features stay off unless the provisioning
/// profile grants a CloudKit container: creating a `CKContainer` without the
/// entitlement raises an exception and ends the app.
enum ISHXCapabilities {
    static let iCloud: Bool = {
        guard let ents = ISHXAppGroup.profileEntitlements else {
            // No profile: Xcode or TrollStore. Trust what the build asked for.
            #if ISHX_FREE
            return false
            #else
            return true
            #endif
        }
        let containers = ents["com.apple.developer.icloud-container-identifiers"] as? [String] ?? []
        return !containers.isEmpty
    }()
}
