import Redis from "ioredis";
import { StreamConsumer, type MessageHandlers } from "./consumer";

const STREAM_PREFIXES = ["market:", "calc:", "heartbeat:"];
const CONSUMER_GROUP = "dashboard";
const CONSUMER_NAME = "dashboard-1";
const SCAN_INTERVAL_MS = 5_000;
/**
 * Reconnect if Redis does not answer for this long. Must exceed the time a read
 * blocks (1 s), or idle streams would look like a dead link.
 */
const SOCKET_TIMEOUT_MS = 5_000;

let redis: Redis;
let subscriberRedis: Redis; // separate connection for blocking XREADGROUP

export function getRedis(): Redis {
  return redis;
}

/** Initialize Redis connections */
export function initRedis(host: string, port: number) {
  // Commands interrupted by a disconnect are resent; all of ours can be repeated.
  const options = { host, port, maxRetriesPerRequest: null, socketTimeout: SOCKET_TIMEOUT_MS };
  redis = new Redis(options);
  subscriberRedis = new Redis(options);
  for (const client of [redis, subscriberRedis]) {
    client.on("error", (err) => console.error("[redis] connection error:", err.message));
  }
}

/**
 * Deliver and persist every message across all discovered streams, forever, scanning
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

  // After a disconnect, messages in a lost reply are only reachable through the
  // pending list.
  subscriberRedis.on("ready", () => consumer.requestCatchUp());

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
