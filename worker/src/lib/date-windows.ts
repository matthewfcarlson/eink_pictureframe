/**
 * Date-bound buckets (migrations/0037_bucket_date_windows.sql): a bucket may
 * carry yearly-recurring, inclusive month/day windows ("Dec 24 - Dec 26",
 * "all of November", "Dec 31 - Jan 1"). Outside all of them the bucket offers
 * nothing; inside one it either takes over or mixes into the rotation of every
 * frame subscribed to it, per buckets.date_takeover (lib/rotation.ts's
 * effectivePool). Pure, and shared with the admin client
 * for the pill text and its "active now" cue.
 */

export interface DateWindow {
  start_month: number; // 1-12
  start_day: number; // 1..days in that month (Feb allows 29)
  end_month: number;
  end_day: number;
}

export interface MonthDay {
  month: number; // 1-12
  day: number; // 1-31
}

/** Per bucket. Generous for "a few holidays", small enough that a bucket's
 *  windows stay a short JSON blob riding in every rotation snapshot. */
export const MAX_DATE_WINDOWS = 12;

/** Feb counts 29 so Feb 29 is selectable; in a non-leap year it just never
 *  comes up (windows compare month/day pairs, no year). */
const DAYS_IN_MONTH = [31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31] as const;

const MONTH_SHORT = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"] as const;
const MONTH_LONG = [
  "January", "February", "March", "April", "May", "June",
  "July", "August", "September", "October", "November", "December",
] as const;

export function daysInMonth(month: number): number {
  return DAYS_IN_MONTH[month - 1] ?? 31;
}

function isValidMonthDay(month: unknown, day: unknown): boolean {
  return (
    Number.isInteger(month) &&
    Number.isInteger(day) &&
    (month as number) >= 1 &&
    (month as number) <= 12 &&
    (day as number) >= 1 &&
    (day as number) <= daysInMonth(month as number)
  );
}

/** Server-side validation of a client-supplied list. `null` clears (same as
 *  `[]`). Nothing caps a window's length: Nov 1 - Nov 30, or even a
 *  near-whole-year wrap, are fine. Duplicates are dropped. */
export function validateDateWindows(input: unknown): { windows: DateWindow[] } | { error: string } {
  if (input === null) return { windows: [] };
  if (!Array.isArray(input)) return { error: "date_windows must be an array (or null to clear)" };
  if (input.length > MAX_DATE_WINDOWS) return { error: `at most ${MAX_DATE_WINDOWS} date windows per bucket` };
  const windows: DateWindow[] = [];
  const seen = new Set<string>();
  for (const item of input) {
    if (typeof item !== "object" || item === null) return { error: "each date window must be an object" };
    const w = item as Record<string, unknown>;
    if (!isValidMonthDay(w.start_month, w.start_day) || !isValidMonthDay(w.end_month, w.end_day)) {
      return { error: "each date window needs a valid start_month/start_day and end_month/end_day" };
    }
    const clean: DateWindow = {
      start_month: w.start_month as number,
      start_day: w.start_day as number,
      end_month: w.end_month as number,
      end_day: w.end_day as number,
    };
    const key = `${clean.start_month}-${clean.start_day}-${clean.end_month}-${clean.end_day}`;
    if (seen.has(key)) continue;
    seen.add(key);
    windows.push(clean);
  }
  return { windows };
}

/** Tolerant read of the stored column: anything malformed is treated as "no
 *  windows" (a normal bucket) rather than a 500 on the device hot path. */
export function parseStoredDateWindows(raw: string | null | undefined): DateWindow[] {
  if (!raw) return [];
  try {
    const result = validateDateWindows(JSON.parse(raw));
    return "windows" in result ? result.windows : [];
  } catch {
    return [];
  }
}

/** The device's local calendar date. `offsetMinutes` is east-positive
 *  (UTC+10 = 600), the convention of schedule_overrides.timezone_offset_minutes. */
export function localMonthDay(epochMs: number, offsetMinutes: number): MonthDay {
  const local = new Date(epochMs + offsetMinutes * 60_000);
  return { month: local.getUTCMonth() + 1, day: local.getUTCDate() };
}

/** Inclusive; a window whose start comes after its end wraps the year end. */
export function isInDateWindow(date: MonthDay, w: DateWindow): boolean {
  const x = date.month * 100 + date.day;
  const start = w.start_month * 100 + w.start_day;
  const end = w.end_month * 100 + w.end_day;
  return start <= end ? x >= start && x <= end : x >= start || x <= end;
}

export function isAnyDateWindowActive(date: MonthDay, windows: readonly DateWindow[]): boolean {
  return windows.some((w) => isInDateWindow(date, w));
}

/** "Dec 24 – Dec 26", "Dec 25", or "All of November" for exactly one whole
 *  month (February's is Feb 1 - Feb 29). */
export function formatDateWindow(w: DateWindow): string {
  const startText = `${MONTH_SHORT[w.start_month - 1]} ${w.start_day}`;
  if (w.start_month === w.end_month && w.start_day === w.end_day) return startText;
  if (
    w.start_month === w.end_month &&
    w.start_day === 1 &&
    w.end_day === daysInMonth(w.end_month)
  ) {
    return `All of ${MONTH_LONG[w.start_month - 1]}`;
  }
  return `${startText} – ${MONTH_SHORT[w.end_month - 1]} ${w.end_day}`;
}

export { MONTH_SHORT, MONTH_LONG };
