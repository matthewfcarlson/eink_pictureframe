/**
 * Named-timezone picker for the schedule forms. The device and the Worker
 * only understand a fixed UTC offset in minutes (the firmware has no tz
 * database and no DST awareness), so this is purely a friendlier way to
 * choose that number: the person picks "America/Denver" and we store its
 * offset *as of right now*. When DST changes the stored offset does not -
 * the schedule drifts by an hour until it is re-saved.
 */

const MIN_OFFSET = -720;
const MAX_OFFSET = 840;

// Used only if the browser lacks Intl.supportedValuesOf (older Safari).
const FALLBACK_ZONES = [
  "UTC", "Pacific/Honolulu", "America/Anchorage", "America/Los_Angeles", "America/Denver",
  "America/Phoenix", "America/Chicago", "America/New_York", "America/Halifax", "America/Sao_Paulo",
  "Atlantic/Azores", "Europe/London", "Europe/Paris", "Europe/Athens", "Europe/Moscow",
  "Asia/Dubai", "Asia/Kolkata", "Asia/Bangkok", "Asia/Shanghai", "Asia/Tokyo",
  "Australia/Sydney", "Pacific/Auckland",
];

/** Offset of `zone` from UTC in minutes at `at`, or null if unknown. */
export function zoneOffsetMinutes(zone: string, at: Date): number | null {
  try {
    const part = new Intl.DateTimeFormat("en-US", { timeZone: zone, timeZoneName: "longOffset" })
      .formatToParts(at)
      .find((p) => p.type === "timeZoneName")?.value;
    if (!part) return null;
    if (part === "GMT") return 0;
    const m = /^GMT([+\-−])(\d{1,2})(?::(\d{2}))?$/.exec(part);
    if (!m) return null;
    const mins = Number(m[2]) * 60 + Number(m[3] ?? 0);
    return m[1] === "+" ? mins : -mins;
  } catch {
    return null;
  }
}

export function formatOffset(minutes: number): string {
  const sign = minutes < 0 ? "-" : "+";
  const abs = Math.abs(minutes);
  const h = String(Math.floor(abs / 60)).padStart(2, "0");
  const m = String(abs % 60).padStart(2, "0");
  return `UTC${sign}${h}:${m}`;
}

function browserZone(): string | null {
  try {
    return Intl.DateTimeFormat().resolvedOptions().timeZone || null;
  } catch {
    return null;
  }
}

function allZones(): string[] {
  const supported = (Intl as any).supportedValuesOf?.("timeZone") as string[] | undefined;
  const zones = supported && supported.length > 0 ? supported.slice() : FALLBACK_ZONES.slice();
  if (!zones.includes("UTC")) zones.push("UTC");
  return zones;
}

/**
 * Fills `select` with every timezone (sorted west to east, then by name),
 * each labelled with its current offset, and selects the best match for
 * `offsetMinutes` (the stored value): the browser's own zone if it has that
 * offset, otherwise the first zone that does. A stored offset no zone uses
 * (or null with no browser zone) gets an explicit "custom" entry so saving
 * never silently changes it. null = "no stored value": pick the browser's zone.
 */
export function populateTimezoneSelect(select: HTMLSelectElement, offsetMinutes: number | null): void {
  const now = new Date();
  const entries: { zone: string; offset: number }[] = [];
  for (const zone of allZones()) {
    const offset = zoneOffsetMinutes(zone, now);
    if (offset === null || offset < MIN_OFFSET || offset > MAX_OFFSET) continue;
    entries.push({ zone, offset });
  }
  entries.sort((a, b) => a.offset - b.offset || a.zone.localeCompare(b.zone));

  select.innerHTML = "";
  for (const { zone, offset } of entries) {
    const opt = document.createElement("option");
    opt.value = zone;
    opt.dataset.offset = String(offset);
    opt.textContent = `${zone.replace(/_/g, " ")} (${formatOffset(offset)})`;
    select.appendChild(opt);
  }

  const mine = browserZone();
  const options = Array.from(select.options);
  let chosen: HTMLOptionElement | undefined;
  if (offsetMinutes === null) {
    chosen = options.find((o) => o.value === mine);
  } else {
    chosen =
      options.find((o) => o.value === mine && Number(o.dataset.offset) === offsetMinutes) ??
      options.find((o) => Number(o.dataset.offset) === offsetMinutes);
    if (!chosen && offsetMinutes >= MIN_OFFSET && offsetMinutes <= MAX_OFFSET) {
      const opt = document.createElement("option");
      opt.value = "custom";
      opt.dataset.offset = String(offsetMinutes);
      opt.textContent = `Custom (${formatOffset(offsetMinutes)})`;
      select.insertBefore(opt, select.firstChild);
      chosen = opt;
    }
  }
  if (chosen) select.value = chosen.value;
}

/** The UTC offset in minutes for the selected timezone (NaN if nothing selected). */
export function selectedOffsetMinutes(select: HTMLSelectElement): number {
  const opt = select.selectedOptions[0];
  return opt?.dataset.offset !== undefined ? Number(opt.dataset.offset) : NaN;
}
