// The dashboard package has no test runner, so its pure chart logic is tested here.
import { describe, expect, test } from "bun:test";
import {
  bufferLivePoint, formatPrice, mergeSeries, SeriesFeed, toSeriesPoint, type SeriesPoint,
} from "../../dashboard/src/lib/series";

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

describe("formatPrice", () => {
  test("shows four decimals, and nothing for unusable prices", () => {
    expect(formatPrice("110.5")).toBe("110.5000");
    for (const price of ["", "abc", "NaN", "Infinity", undefined as unknown as string]) {
      expect(formatPrice(price)).toBeNull();
    }
  });
});

describe("bufferLivePoint", () => {
  test("keeps the latest point per second, up to the limit", () => {
    const buffer: SeriesPoint[] = [];
    for (const [time, value] of [[1, 1], [1, 1.5], [2, 2], [2, 2.5], [2, 2.7], [3, 3]]) {
      bufferLivePoint(buffer, { time, value }, 2);
    }
    expect(buffer).toEqual([
      { time: 2, value: 2.7 },
      { time: 3, value: 3 },
    ]);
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

describe("SeriesFeed", () => {
  const point = (time: number) => ({ price: `${time}`, timestamp: time * 1_000 });
  const times = (points: SeriesPoint[] | null) => points?.map((p) => p.time);

  test("shows history that arrives after a failed request, with the live points so far", () => {
    const feed = new SeriesFeed();
    feed.live(point(10));
    expect(feed.history(undefined)).toBeNull(); // the first request failed
    feed.live(point(11));
    expect(times(feed.history([point(8), point(9)]))).toEqual([8, 9, 10, 11]); // a refetch
    expect(feed.live(point(12))?.time).toBe(12);
  });

  test("shows history that arrives after an empty response", () => {
    const feed = new SeriesFeed();
    expect(feed.history([])).toBeNull();
    expect(times(feed.history([point(8)]))).toEqual([8]);
  });

  test("shows history once", () => {
    const feed = new SeriesFeed();
    feed.history([point(8)]);
    expect(feed.history([point(8), point(9)])).toBeNull();
  });

  test("skips stale live points", () => {
    const feed = new SeriesFeed();
    feed.history([point(8)]);
    expect(feed.live(point(7))).toBeNull();
    expect(feed.live(point(8))?.time).toBe(8);
  });

  test("a time far in the future does not block later points", () => {
    const now = Math.floor(Date.now() / 1_000);
    const microseconds = { price: "1", timestamp: now * 1_000_000 };
    const feed = new SeriesFeed();
    expect(feed.live(microseconds)).toBeNull();
    expect(feed.live(point(now))?.time).toBe(now);
    expect(times(new SeriesFeed().history([microseconds, point(now)]))).toEqual([now]);
    // The publisher's clock may be somewhat ahead of the browser's.
    expect(feed.live(point(now + 60))?.time).toBe(now + 60);
  });
});
