import Redis from "ioredis";
import { StreamConsumer, type MessageHandlers } from "./consumer";

const STREAM_PREFIXES = ["market:", "calc:", "heartbeat:"];
const CONSUMER_GROUP = "dashboard";
const CONSUMER_NAME = "dashboard-1";
const SCAN_INTERVAL_MS = 5_000;

let redis: Redis;
let subscriberRedis: Redis; // separate connection for blocking XREADGROUP

export function getRedis(): Redis {
  return redis;
}

/** Initialize Redis connections */
export function initRedis(host: string, port: number) {
  redis = new Redis({ host, port, maxRetriesPerRequest: null });
  subscriberRedis = new Redis({ host, port, maxRetriesPerRequest: null });
  for (const client of [redis, subscriberRedis]) {
    client.on("error", (err) => console.error("[redis] connection error:", err.message));
  }
}

/**
 * Consume every message across all discovered streams, forever, scanning
 * periodically for new streams. See StreamConsumer for delivery guarantees.
 */
export async function startConsumer(handlers: MessageHandlers): Promise<never> {
  const consumer = new StreamConsumer({
    client: redis,
    blockingClient: subscriberRedis,
    prefixes: STREAM_PREFIXES,
    group: CONSUMER_GROUP,
    consumer: CONSUMER_NAME,
    handlers,
  });

  // ioredis silently resends a read interrupted by a disconnect. Messages in
  // the lost reply are then only reachable through the pending list.
  subscriberRedis.on("ready", () => consumer.requestDrain());

  const discover = async () => {
    try {
      await consumer.discover();
    } catch (err) {
      console.error("[redis] stream discovery failed:", err);
    }
  };
  await discover();
  setInterval(discover, SCAN_INTERVAL_MS);

  return consumer.run();
}
