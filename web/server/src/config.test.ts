import { describe, expect, test } from "bun:test";
import { loadConfig } from "./config";

describe("loadConfig", () => {
  test("listens on the local machine only unless told otherwise", () => {
    expect(loadConfig({}).web).toEqual({ hostname: "127.0.0.1", port: 3000 });
    expect(loadConfig({ WEB_HOST: "", WEB_PORT: "" }).web.hostname).toBe("127.0.0.1");
    expect(loadConfig({ WEB_HOST: "0.0.0.0", WEB_PORT: "8080" }).web).toEqual({
      hostname: "0.0.0.0",
      port: 8080,
    });
  });

  test("uses the same default database as the C++ library", () => {
    expect(loadConfig({ TSDB_HOST: "db" }).database).toEqual({
      host: "db",
      port: 5432,
      database: "finkit",
      username: "postgres",
      password: "",
    });
  });

  test("prefers TSDB_* over POSTGRES_*", () => {
    const env = { TSDB_HOST: "a", POSTGRES_HOST: "b", POSTGRES_DB: "prices", TSDB_DATABASE: "" };
    expect(loadConfig(env).database).toMatchObject({ host: "a", database: "prices" });
  });

  test("disables persistence without a database host", () => {
    expect(loadConfig({ TSDB_DATABASE: "finkit" }).database).toBeUndefined();
  });
});
