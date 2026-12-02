import Foundation
import CryptoKit

// C ABI shared with Objective-C and the macOS regression harness.
@_cdecl("AZEd25519Verify")
public func AZEd25519Verify(
    _ message: UnsafePointer<UInt8>?, _ messageLength: Int,
    _ signature: UnsafePointer<UInt8>?, _ signatureLength: Int,
    _ publicKey: UnsafePointer<UInt8>?, _ keyLength: Int
) -> Int32 {
    guard let message = message, let signature = signature, let publicKey = publicKey,
          messageLength > 0, messageLength <= 65536,
          signatureLength == 64, keyLength == 32 else { return 0 }
    do {
        let key = try Curve25519.Signing.PublicKey(
            rawRepresentation: Data(bytes: publicKey, count: keyLength))
        return key.isValidSignature(
            Data(bytes: signature, count: signatureLength),
            for: Data(bytes: message, count: messageLength)) ? 1 : 0
    } catch {
        return 0
    }
}
