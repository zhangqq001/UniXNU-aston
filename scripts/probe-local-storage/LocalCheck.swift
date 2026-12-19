// SPDX-License-Identifier: MIT
import Foundation
import LocalAuthentication
import Security

// This diagnostic handles only a nonsecret marker that it creates itself.
// The probe has no API for accepting a service, account name, secret or search query.
struct Trial: Codable, Equatable {
    let add: Int32
    let read: Int32?
    let matched: Bool?
    let remove: Int32?

    var ok: Bool { add == 0 && read == 0 && matched == true && remove == 0 }
    var leftMarker: Bool { add == 0 && remove != 0 }
}

struct Sample: Codable {
    let policyAvailable: Bool
    let policyError: Int?
    let ordinary: Trial
    let withContext: Trial?
    let simulator: Bool
}

struct ReadResult {
    let status: Int32
    let matches: Bool
}

// A duplicate or failed insertion grants no right to read or delete anything.
// A failed read must still be followed by cleanup of the item we inserted.
func runTrial(insert: () -> Int32, read: () -> ReadResult, remove: () -> Int32) -> Trial {
    let added = insert()
    guard added == errSecSuccess else {
        return Trial(add: added, read: nil, matched: nil, remove: nil)
    }
    let result = read()
    let deleted = remove()
    return Trial(add: added, read: result.status,
                 matched: result.status == errSecSuccess ? result.matches : nil, remove: deleted)
}

enum LocalCheck {
    private static func marker(using context: LAContext?) -> Trial {
        let marker = Data("local-storage-check-v1".utf8)
        let service = (Bundle.main.bundleIdentifier ?? "localhost.LocalCheck") + ".marker"
        let lookup: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: service,
            kSecAttrAccount as String: UUID().uuidString,
            kSecAttrSynchronizable as String: false
        ]
        var request = lookup
        if let context {
            request[kSecUseAuthenticationContext as String] = context
        }
        return runTrial(insert: {
            var record = request
            record[kSecAttrAccessible as String] = kSecAttrAccessibleWhenUnlockedThisDeviceOnly
            record[kSecValueData as String] = marker
            return SecItemAdd(record as CFDictionary, nil)
        }, read: {
            var query = request
            query[kSecReturnData as String] = true
            query[kSecMatchLimit as String] = kSecMatchLimitOne
            var data: CFTypeRef?
            let status = SecItemCopyMatching(query as CFDictionary, &data)
            return ReadResult(status: status, matches: (data as? Data) == marker)
        }, remove: {
            // Cleanup uses the unchanged, exact lookup for the item created in this call.
            SecItemDelete(lookup as CFDictionary)
        })
    }

    static func run() -> Sample {
        let availability = LAContext()
        var error: NSError?
        let available = availability.canEvaluatePolicy(.deviceOwnerAuthentication, error: &error)
        availability.invalidate()
        let ordinary = marker(using: nil)
        let fresh = LAContext()
        defer { fresh.invalidate() }
        let explicit = ordinary.leftMarker ? nil : marker(using: fresh)
        #if targetEnvironment(simulator)
        let simulator = true
        #else
        let simulator = false
        #endif
        return Sample(policyAvailable: available, policyError: available ? nil : error?.code,
                      ordinary: ordinary, withContext: explicit, simulator: simulator)
    }
}
