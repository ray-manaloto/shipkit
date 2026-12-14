# Shared OpenAI PR review

`.github/workflows/openai-review.yml` is a reusable workflow. It reads a pull request's file
patches through the GitHub API, reviews them, and posts one advisory comment. The calling
repository is not checked out and carries none of the reviewer code.

## What a caller needs

1. The workflow below as `.github/workflows/openai-pr-review.yml` on the default branch, with
   `<SHA>` replaced by a full commit of this repository.
2. An environment named `openai-pr-review`. First restrict it under **Selected branches and tags**
   to the default branch only, then add the secret `OPENAI_REVIEW_API_KEY`. Without that rule,
   a workflow pushed on any branch can name the environment and read the key.
3. An Actions policy that allows this reusable workflow, `actions/checkout`,
   `actions/upload-artifact` and `actions/download-artifact`.
4. In a public repository, an Actions event policy that allows `pull_request_target` and
   `workflow_dispatch` for `.github/workflows/openai-pr-review.yml`. GitHub's
   [default policy](https://docs.github.com/en/actions/reference/security/securely-using-pull_request_target#default-policy-for-pull_request_target)
   blocks `pull_request_target` in affected public repositories.

The snippet assumes the default branch is `main`; change `branches:` if it is not.

```yaml
name: OpenAI PR review
run-name: ${{ inputs.expected_head && format('OpenAI review PR {0} head {1}', inputs.pr_number, inputs.expected_head) || github.event.pull_request.title || 'Manual OpenAI review' }}

on:
  pull_request_target: # zizmor: ignore[dangerous-triggers] Runs pinned reviewer code; PR patches are data only.
    types: [opened, ready_for_review, synchronize]
    branches: [main]
  workflow_dispatch:
    inputs:
      pr_number:
        description: Open pull request targeting the default branch
        required: true
        type: string
      allow_private_diff:
        description: Allow sending patches if this repository is private
        required: false
        type: boolean
        default: false
      expected_head:
        description: Review only this PR head
        required: false
        type: string

permissions: {}

concurrency:
  group: openai-pr-review-${{ github.event.pull_request.number || inputs.pr_number }}
  cancel-in-progress: true

jobs:
  review:
    permissions:
      contents: read # check out the reviewer
      pull-requests: write # post the advisory comment
    uses: ray-manaloto/shipkit/.github/workflows/openai-review.yml@<SHA> # <version or date of that commit>
    with:
      pr_number: ${{ inputs.pr_number }}
      expected_head: ${{ inputs.expected_head }}
      allow_private_diff: ${{ inputs.allow_private_diff || false }}
    secrets:
      # jactionlint ignore=secrets-outside-env
      # The secret lives in the environment the called job declares; a caller job cannot name one.
      OPENAI_REVIEW_API_KEY: ${{ secrets.OPENAI_REVIEW_API_KEY }}
```

Optional inputs: `focus` (what the reviewer should look for) and `triage_min_severity` (0 to 3,
default 1.0: findings scoring lower go to the run summary and artifact, not the comment; set `'0'`
to post everything, as dotfiles-v2 does today).
A private repository is skipped unless the caller sets `automatic_private_diff: true`.

Only `package-lock.json`, `npm-shrinkwrap.json` and the paths in the `generated_paths` input
(globs, empty by default) are skipped as `generated-or-lockfile`. A rename is skipped that way only
when the old and new paths both qualify. A `generated/` folder or any other `*.lock` file is
reviewed like other files, so list a large generated file or lockfile in `generated_paths`. In
these globs `*` stops at `/`: `*.lock` matches only a top-level file, `**/*.lock` any depth.

The request budget goes to files with added lines first, largest first. A removed file is listed as
skipped with reason `deleted` and takes no budget. A rename whose blob is unchanged is listed as
`renamed` and an added empty file as `empty`. Anything else without a patch (a binary file, say)
stays `missing-patch`.
A file renamed out of a generated path into a reviewed one is also listed as `missing-patch`, with
or without edits: its hunks are reviewed, but the rest of the file never was.

Protected paths are never excused: `.github/**`, hook config, tests, mise config and task folders,
and `CODEOWNERS`. A removal there is reviewed as its deletion patch, and an unchanged rename or an
added empty file as a note. The `protected_paths` input (globs separated by spaces or newlines)
replaces the list, and wins over `generated_paths`.

When files changed but no request could read any of them (too many files, all oversized, binary or
sensitive), the reviewer posts a partial review with no findings instead of declining, so a merge
gate does not take it for an unavailable service.

A failed or refused triage posts the model's findings as untriaged. A finding that cites a line
outside the patch sent is discarded, counted and listed. Both mark the artifact `untriaged` (a
discarded finding only when it is above low), which a merge gate blocks.

Add a `paths:` filter in the caller to skip documentation-only changes.

## Names other tools depend on

Keep the caller's file name, `name` and `run-name`. The reusable workflow keeps the artifact name
`openai-review-{auto|manual}-{pr}-{base}-{head}-{ready|empty|untriaged}` and the comment heading.

## Tests

`python3 -B -m unittest discover -s .github/openai-review -p 'test_*.py'`
