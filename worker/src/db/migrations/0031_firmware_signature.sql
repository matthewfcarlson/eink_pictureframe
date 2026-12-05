-- Detached OTA signature for each cataloged firmware release: base64 of a
-- 64-byte ECDSA P-256 (r||s) signature over
--   "eink-fw-v1|<board>|<version>|<sha256>"
-- made in CI with the release signing key (firmware/tools/fw_sign.mjs; asset
-- firmware-<board>.bin.sig on the GitHub release). The frame verifies it against
-- the public key compiled into it before installing, so the server (or anyone
-- between it and the frame) can't make a frame run a binary the maintainer
-- didn't sign. NULL = a release cataloged before signing existed: never offered.
ALTER TABLE firmware_releases ADD COLUMN signature TEXT;
