#pragma once

// Public trust anchor, 64 lowercase hexadecimal characters (32 raw bytes).
// Maintainer-provided public key; private key is stored outside the source tree.
// Do not trust a key supplied by the IPA manifest or by an untrusted fork.
#define AZ_PUBLISHER_PUBLIC_KEY_HEX "a1aa45de683516a270b750c5aba67c1c467645b60f3aa73a4b7835c28ac08bd5"
