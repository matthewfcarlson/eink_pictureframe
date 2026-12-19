-- Date-bound buckets: yearly-recurring, inclusive month/day windows during
-- which a bucket is shown (e.g. Dec 24 - Dec 26). JSON array of
-- {start_month, start_day, end_month, end_day}, validated server-side by
-- lib/date-windows.ts's validateDateWindows. NULL (or []) = a normal bucket,
-- shown all year. Outside its windows a date-bound bucket offers no images;
-- inside one it takes over every subscribed frame's rotation
-- (lib/rotation.ts). Numbered 0037: 0036 is reserved for a parallel change.
ALTER TABLE buckets ADD COLUMN date_windows TEXT;
