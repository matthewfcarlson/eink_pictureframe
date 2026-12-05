#pragma once
// OTA signing PUBLIC key (P-256, uncompressed point, hex). Written by
// tools/fw_sign.mjs keygen. The matching private key signs every release in CI
// (secret OTA_SIGNING_KEY) and is never committed. A custom build may instead
// pass -DOTA_SIGNING_PUBLIC_KEY_HEX=\"...\" - see the header of tools/fw_sign.mjs.
#ifndef OTA_SIGNING_PUBLIC_KEY_HEX
#define OTA_SIGNING_PUBLIC_KEY_HEX "04d2ec3db646f55197d30a0f7990664bbcde55af63e1c56252ac23aebf28971fe6531f7f354043ad6b3c6b9487af99485a56bb20a496846a91abe135c5941a9242"
#endif
