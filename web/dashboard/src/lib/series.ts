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
 * Append a live point to a buffer in ascending time order, keeping only the
 * latest point per second and at most `max` points.
 */
export function bufferLivePoint(buffer: SeriesPoint[], point: SeriesPoint, max: number) {
  if (buffer[buffer.length - 1]?.time === point.time) {
    buffer[buffer.length - 1] = point;
    return;
  }
  buffer.push(point);
  if (buffer.length > max) buffer.shift();
}

/**
 * Merge history with live points received while it was loading, into the
 * strictly ascending order the chart requires. Where several points share a
 * second the latest wins, and live wins over history.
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

/** Live points (one per second) kept in case history is still to come. */
const MAX_BUFFERED_POINTS = 10_000;

/** Decides what a chart shows as live points and history arrive in any order. */
export class SeriesFeed {
  private lastTime = 0;
  private seeded = false;
  private buffer: SeriesPoint[] = [];

  /** Accept a live point. Returns the point to append to the chart, or null. */
  live(price: PricePoint): SeriesPoint | null {
    const point = toSeriesPoint(price);
    // The chart throws on out-of-order times; skip stale points.
    if (!point || point.time < this.lastTime) return null;
    this.lastTime = point.time;
    if (!this.seeded) bufferLivePoint(this.buffer, point, MAX_BUFFERED_POINTS);
    return point;
  }

  /**
   * Accept a history response, or undefined if there is none. Returns the points
   * to replace the chart's with, or null. Only the first with any points is
   * used; until then a later request may still succeed, so live points are kept.
   */
  history(history: PricePoint[] | undefined): SeriesPoint[] | null {
    if (this.seeded || !history?.length) return null;
    const points = mergeSeries(history, this.buffer);
    if (points.length === 0) return null;
    this.seeded = true;
    this.buffer = [];
    this.lastTime = points[points.length - 1].time;
    return points;
  }
}
