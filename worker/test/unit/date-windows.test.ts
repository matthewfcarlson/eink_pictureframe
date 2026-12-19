import { describe, expect, it } from "vitest";
import {
  MAX_DATE_WINDOWS,
  formatDateWindow,
  isAnyDateWindowActive,
  isInDateWindow,
  localMonthDay,
  parseStoredDateWindows,
  validateDateWindows,
  type DateWindow,
} from "../../src/lib/date-windows";

const w = (sm: number, sd: number, em: number, ed: number): DateWindow => ({
  start_month: sm,
  start_day: sd,
  end_month: em,
  end_day: ed,
});
const md = (month: number, day: number) => ({ month, day });

describe("isInDateWindow", () => {
  const christmas = w(12, 24, 12, 26);
  it("is inclusive at both ends", () => {
    expect(isInDateWindow(md(12, 23), christmas)).toBe(false);
    expect(isInDateWindow(md(12, 24), christmas)).toBe(true);
    expect(isInDateWindow(md(12, 25), christmas)).toBe(true);
    expect(isInDateWindow(md(12, 26), christmas)).toBe(true);
    expect(isInDateWindow(md(12, 27), christmas)).toBe(false);
  });

  it("wraps the year end", () => {
    const newYear = w(12, 31, 1, 1);
    expect(isInDateWindow(md(12, 30), newYear)).toBe(false);
    expect(isInDateWindow(md(12, 31), newYear)).toBe(true);
    expect(isInDateWindow(md(1, 1), newYear)).toBe(true);
    expect(isInDateWindow(md(1, 2), newYear)).toBe(false);
    expect(isInDateWindow(md(6, 1), newYear)).toBe(false);
  });

  it("handles a whole-month window (all of November)", () => {
    const november = w(11, 1, 11, 30);
    expect(isInDateWindow(md(10, 31), november)).toBe(false);
    for (let day = 1; day <= 30; day++) expect(isInDateWindow(md(11, day), november)).toBe(true);
    expect(isInDateWindow(md(12, 1), november)).toBe(false);
  });

  it("handles a single day and a long multi-month wrap", () => {
    expect(isInDateWindow(md(7, 4), w(7, 4, 7, 4))).toBe(true);
    expect(isInDateWindow(md(7, 5), w(7, 4, 7, 4))).toBe(false);
    const winter = w(11, 15, 2, 29); // ~3.5 months, no length cap
    expect(isInDateWindow(md(1, 15), winter)).toBe(true);
    expect(isInDateWindow(md(2, 28), winter)).toBe(true);
    expect(isInDateWindow(md(3, 1), winter)).toBe(false);
  });

  it("Feb 29 windows just compare month/day", () => {
    expect(isInDateWindow(md(2, 29), w(2, 29, 2, 29))).toBe(true);
    expect(isInDateWindow(md(2, 28), w(2, 29, 2, 29))).toBe(false);
    expect(isInDateWindow(md(3, 1), w(2, 29, 2, 29))).toBe(false);
  });

  it("isAnyDateWindowActive checks every window", () => {
    const windows = [w(10, 1, 10, 31), w(12, 24, 12, 26)];
    expect(isAnyDateWindowActive(md(10, 15), windows)).toBe(true);
    expect(isAnyDateWindowActive(md(12, 25), windows)).toBe(true);
    expect(isAnyDateWindowActive(md(11, 15), windows)).toBe(false);
    expect(isAnyDateWindowActive(md(11, 15), [])).toBe(false);
  });
});

describe("localMonthDay", () => {
  it("uses UTC with no offset", () => {
    expect(localMonthDay(Date.UTC(2026, 11, 24, 12), 0)).toEqual(md(12, 24));
  });

  it("an east offset crosses midnight forward (and across the year)", () => {
    // 2026-12-31 20:00 UTC is already Jan 1 in UTC+10.
    expect(localMonthDay(Date.UTC(2026, 11, 31, 20), 600)).toEqual(md(1, 1));
    expect(localMonthDay(Date.UTC(2026, 11, 31, 13, 59), 600)).toEqual(md(12, 31));
  });

  it("a west offset crosses midnight backward (and across the year)", () => {
    // 2027-01-01 03:00 UTC is still Dec 31 in UTC-8.
    expect(localMonthDay(Date.UTC(2027, 0, 1, 3), -480)).toEqual(md(12, 31));
    expect(localMonthDay(Date.UTC(2027, 0, 1, 8), -480)).toEqual(md(1, 1));
  });

  it("handles half-hour offsets and leap days", () => {
    expect(localMonthDay(Date.UTC(2026, 11, 23, 18, 30), 330)).toEqual(md(12, 24));
    expect(localMonthDay(Date.UTC(2028, 1, 29, 12), 0)).toEqual(md(2, 29));
  });
});

describe("validateDateWindows", () => {
  it("accepts valid windows, including wraps, Feb 29 and whole months", () => {
    const input = [w(12, 24, 12, 26), w(12, 31, 1, 1), w(2, 29, 2, 29), w(11, 1, 11, 30)];
    expect(validateDateWindows(input)).toEqual({ windows: input });
  });

  it("null and [] both clear", () => {
    expect(validateDateWindows(null)).toEqual({ windows: [] });
    expect(validateDateWindows([])).toEqual({ windows: [] });
  });

  it("drops extra fields and duplicates", () => {
    expect(validateDateWindows([{ ...w(1, 1, 1, 2), junk: 1 }, w(1, 1, 1, 2)])).toEqual({ windows: [w(1, 1, 1, 2)] });
  });

  it.each([
    ["not an array", { start_month: 1 }],
    ["a non-object item", [5]],
    ["month 0", [w(0, 1, 1, 1)]],
    ["month 13", [w(1, 1, 13, 1)]],
    ["day 0", [w(1, 0, 1, 1)]],
    ["Apr 31", [w(4, 31, 5, 1)]],
    ["Feb 30", [w(2, 1, 2, 30)]],
    ["a fractional day", [w(1, 1.5, 1, 2)]],
    ["a string month", [{ start_month: "1", start_day: 1, end_month: 1, end_day: 2 }]],
    ["a missing field", [{ start_month: 1, start_day: 1, end_month: 1 }]],
  ])("rejects %s", (_label, input) => {
    expect(validateDateWindows(input)).toHaveProperty("error");
  });

  it(`caps the count at ${MAX_DATE_WINDOWS}`, () => {
    const many = Array.from({ length: MAX_DATE_WINDOWS + 1 }, (_, i) => w(1, i + 1, 1, i + 1));
    expect(validateDateWindows(many)).toHaveProperty("error");
    expect(validateDateWindows(many.slice(0, MAX_DATE_WINDOWS))).toEqual({ windows: many.slice(0, MAX_DATE_WINDOWS) });
  });
});

describe("parseStoredDateWindows", () => {
  it("round-trips and treats junk as none", () => {
    expect(parseStoredDateWindows(JSON.stringify([w(12, 24, 12, 26)]))).toEqual([w(12, 24, 12, 26)]);
    expect(parseStoredDateWindows(null)).toEqual([]);
    expect(parseStoredDateWindows("not json")).toEqual([]);
    expect(parseStoredDateWindows(JSON.stringify([w(13, 1, 1, 1)]))).toEqual([]);
  });
});

describe("formatDateWindow", () => {
  it("formats ranges, single days and whole months", () => {
    expect(formatDateWindow(w(12, 24, 12, 26))).toBe("Dec 24 – Dec 26");
    expect(formatDateWindow(w(12, 31, 1, 1))).toBe("Dec 31 – Jan 1");
    expect(formatDateWindow(w(12, 25, 12, 25))).toBe("Dec 25");
    expect(formatDateWindow(w(11, 1, 11, 30))).toBe("All of November");
    expect(formatDateWindow(w(10, 1, 10, 31))).toBe("All of October");
    expect(formatDateWindow(w(2, 1, 2, 29))).toBe("All of February");
    expect(formatDateWindow(w(11, 1, 11, 29))).toBe("Nov 1 – Nov 29");
  });
});
