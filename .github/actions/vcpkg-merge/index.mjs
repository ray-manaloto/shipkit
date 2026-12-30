import { execFileSync } from "node:child_process";
import { decide } from "./policy.mjs";

const { GITHUB_REPOSITORY: repo, GH_TOKEN, APP_TOKEN, PHASE, HOME, PATH } = process.env;
const gh = (token, args) =>
  execFileSync("gh", args, { env: { HOME, PATH, GH_TOKEN: token }, encoding: "utf8" });
decide(
  PHASE,
  process.env,
  (route, ...flags) => JSON.parse(gh(GH_TOKEN, ["api", `repos/${repo}/${route}`, ...flags])),
  (number, ...flags) => gh(APP_TOKEN, ["pr", "merge", String(number), "--repo", repo, ...flags]),
);
