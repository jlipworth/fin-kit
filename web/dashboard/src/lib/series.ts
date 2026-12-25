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

/** Convert to a chart point, or null if the time or price is unusable. */
export function toSeriesPoint({ price, timestamp }: PricePoint): SeriesPoint | null {
  const time = Math.floor(timestamp / 1000);
  const value = parseFloat(price);
  // A missing timestamp arrives as 0/null/NaN; don't plot it at 1970-01-01.
  if (!Number.isFinite(time) || time <= 0 || !Number.isFinite(value)) return null;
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
