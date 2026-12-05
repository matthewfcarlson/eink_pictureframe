import { describe, expect, it } from "vitest";
import { BOARD_GEOMETRY, DEFAULT_BOARD_ID, resolveImageBoard } from "../../src/lib/media-constants";

describe("resolveImageBoard", () => {
  it("passes through boards that have their own variants", () => {
    expect(resolveImageBoard("ee04-7in3")).toBe("ee04-7in3");
    expect(resolveImageBoard("ee02-7in09")).toBe("ee02-7in09");
  });

  it("maps the 133C02 dev kit onto the shared 7.09\" variant", () => {
    expect(resolveImageBoard("133c02-7in09")).toBe("ee02-7in09");
  });

  it("falls back to the default board for missing/unknown ids", () => {
    expect(resolveImageBoard(null)).toBe(DEFAULT_BOARD_ID);
    expect(resolveImageBoard("nope")).toBe(DEFAULT_BOARD_ID);
  });

  it("the 7.09\" panel is native portrait with no rotation", () => {
    expect(BOARD_GEOMETRY["ee02-7in09"]).toEqual({ displayWidth: 1200, displayHeight: 1600, needsRotation: false });
  });
});
