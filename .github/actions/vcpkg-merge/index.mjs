import { gh, get } from "../github.mjs";
import { decide } from "./policy.mjs";

const { GITHUB_REPOSITORY: repo, APP_TOKEN, PHASE } = process.env;
decide(PHASE, process.env, get, (number, ...flags) =>
  gh(APP_TOKEN, ["pr", "merge", String(number), "--repo", repo, ...flags]),
);
