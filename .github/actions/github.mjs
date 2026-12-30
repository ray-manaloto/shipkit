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
  const endpoint = route === "graphql" ? route : `repos/${repo}/${route}`;
  return JSON.parse(gh(GH_TOKEN, ["api", endpoint, ...flags]));
}

export function write(route, body, method = "POST") {
  const args = ["api", "--method", method, `repos/${repo}/${route}`];
  if (body) args.push("--input", "-");
  const result = gh(GH_TOKEN, args, JSON.stringify(body));
  if (result.trim()) return JSON.parse(result);
}
