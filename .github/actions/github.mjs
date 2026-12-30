import { execFileSync } from "node:child_process";

const { GITHUB_REPOSITORY: repo, GH_TOKEN, HOME, PATH } = process.env;

// Never pass the App token to a read or the job token to a merge.
export function gh(token, args, input) {
  return execFileSync("gh", args, {
    env: { HOME, PATH, GH_TOKEN: token },
    encoding: "utf8",
    maxBuffer: 16 * 1024 * 1024,
    input,
  });
}

export function get(route, ...flags) {
  return JSON.parse(gh(GH_TOKEN, ["api", `repos/${repo}/${route}`, ...flags]));
}

export function post(route, body) {
  const args = ["api", "--method", "POST", `repos/${repo}/${route}`];
  if (body) args.push("--input", "-");
  const result = gh(GH_TOKEN, args, JSON.stringify(body));
  if (result.trim()) return JSON.parse(result);
}
