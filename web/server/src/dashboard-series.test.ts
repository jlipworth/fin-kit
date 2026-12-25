// The dashboard package has no test runner, so its pure chart logic is tested here.
import { describe, expect, test } from "bun:test";
import { mergeSeries, toSeriesPoint } from "../../dashboard/src/lib/series";

describe("toSeriesPoint", () => {
  test("converts milliseconds to whole seconds", () => {
    expect(toSeriesPoint({ price: "110.5", timestamp: 1_999 })).toEqual({ time: 1, value: 110.5 });
  });

  test("rejects unusable times and prices", () => {
    for (const timestamp of [0, 999, -5_000, NaN, Infinity, null as unknown as number]) {
      expect(toSeriesPoint({ price: "1", timestamp })).toBeNull();
    }
    expect(toSeriesPoint({ price: "abc", timestamp: 5_000 })).toBeNull();
    expect(toSeriesPoint({ price: undefined as unknown as string, timestamp: 5_000 })).toBeNull();
  });
});

describe("mergeSeries", () => {
  test("keeps history when live points arrived first", () => {
    const history = [
      { price: "3", timestamp: 3_000 },
      { price: "1", timestamp: 1_000 },
    ];
    expect(mergeSeries(history, [{ time: 4, value: 4 }])).toEqual([
      { time: 1, value: 1 },
      { time: 3, value: 3 },
      { time: 4, value: 4 },
    ]);
  });

  test("yields one point per second: latest wins, live over history", () => {
    const history = [
      { price: "1.9", timestamp: 1_900 },
      { price: "1.1", timestamp: 1_100 },
      { price: "2", timestamp: 2_000 },
      { price: "9", timestamp: 0 },
    ];
    expect(mergeSeries(history, [{ time: 2, value: 2.5 }])).toEqual([
      { time: 1, value: 1.9 },
      { time: 2, value: 2.5 },
    ]);
  });
});
