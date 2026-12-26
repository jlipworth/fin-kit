/** A price at a point in time, as received from the server. */
export interface PricePoint {
  price: string;
  timestamp: number;
}

/** A chart point; `time` is in whole seconds since the epoch. */
export interface SeriesPoint {
  time: number;
  value: number;
}

/**
 * How far a point may be ahead of the browser's clock. One much later, such as
 * a time in microseconds, would hide every point until then.
 */
const MAX_CLOCK_SKEW_MS = 60 * 60 * 1_000;

/** Convert to a chart point, or null if the time or price is unusable. */
export function toSeriesPoint({ price, timestamp }: PricePoint): SeriesPoint | null {
  const time = Math.floor(timestamp / 1000);
  const value = parseFloat(price);
  // A missing timestamp arrives as 0/null/NaN; don't plot it at 1970-01-01.
  if (!Number.isFinite(time) || time <= 0 || !Number.isFinite(value)) return null;
  if (timestamp > Date.now() + MAX_CLOCK_SKEW_MS) return null;
  return { time, value };
}

/** Format a price for display, or null if it is missing or malformed. */
export function formatPrice(price: string): string | null {
  const value = parseFloat(price);
  return Number.isFinite(value) ? value.toFixed(4) : null;
}

/**
 * Merge history with the points already shown, into the strictly ascending order the
 * chart requires. Where several points share a second the latest wins, and live wins over
 * history.
 */
export function mergeSeries(history: PricePoint[], live: SeriesPoint[]): SeriesPoint[] {
  const byTime = new Map<number, number>();
  for (const point of [...history].sort((a, b) => a.timestamp - b.timestamp)) {
    const converted = toSeriesPoint(point);
    if (converted) byTime.set(converted.time, converted.value);
  }
  for (const { time, value } of live) byTime.set(time, value);
  return [...byTime].map(([time, value]) => ({ time, value })).sort((a, b) => a.time - b.time);
}

/** Decides what a chart shows as live points and history arrive in any order. */
export class SeriesFeed {
  private lastTime = 0;

  /** Accept a live point. Returns the point to append to the chart, or null. */
  live(price: PricePoint): SeriesPoint | null {
    const point = toSeriesPoint(price);
    // The chart throws on out-of-order times; skip stale points.
    if (!point || point.time < this.lastTime) return null;
    this.lastTime = point.time;
    return point;
  }

  /**
   * Accept a history response, or undefined if there is none, given the points
   * `shown` in the chart. Returns the points to replace them with, or null if
   * the response adds none. It adds some at first, and after an interruption.
   */
  history(history: PricePoint[] | undefined, shown: SeriesPoint[]): SeriesPoint[] | null {
    if (!history?.length) return null;
    const points = mergeSeries(history, shown);
    if (points.length === shown.length) return null;
    this.lastTime = Math.max(this.lastTime, points[points.length - 1].time);
    return points;
  }
}
