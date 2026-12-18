-- Beta channel: a release published on GitHub as a pre-release is cataloged
-- with prerelease = 1 and offered only to devices on the 'beta' channel
-- (lib/firmware-target.ts). Un-marking it on GitHub promotes it: the next sync
-- flips this to 0 and every 'stable' device on that board gets it. Existing
-- rows were all full releases.
ALTER TABLE firmware_releases ADD COLUMN prerelease INTEGER NOT NULL DEFAULT 0;
