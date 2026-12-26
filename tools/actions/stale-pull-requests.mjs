#!/usr/bin/env node

// Marks inactive pull requests as stale, then closes them.
//
// `actions/stale` relies on `updated_at`, which changes for reasons unrelated to
// a pull request: force-pushing to the base branch updates every pull request
// that targets it. This script only counts activity from people: comments,
// reviews, commits, force-pushes to the pull request, reopening it, marking it
// as ready for review, and removing its `stale` label.
//
// Requires the `gh` CLI. To print the actions without performing them:
// $ GITHUB_REPOSITORY=nodejs/node ./stale-pull-requests.mjs --dry-run

import { execFileSync } from 'node:child_process';
import { setTimeout as sleep } from 'node:timers/promises';
import { pathToFileURL } from 'node:url';

const DAY = 24 * 60 * 60 * 1000;
const DAYS_BEFORE_STALE = 90;
const DAYS_BEFORE_CLOSE = 30;
const DAYS_BEFORE_CLOSE_FLAGGED = 14;
// Limits the notifications sent by a single run, the next runs handle the rest.
const MAX_ACTIONS_PER_RUN = 50;

const STALE_LABEL = 'stale';
const EXEMPT_LABEL = 'never-stale';
const FLAGGED_LABELS = ['agentscan:automated-account', 'agentscan:community-flagged'];

// Automation that uses a regular user account, which GitHub doesn't report as a bot.
const AUTOMATION_ACCOUNTS = ['nodejs-github-bot'];

const MESSAGES = {
  'mark': `This pull request has been marked as stale due to ${DAYS_BEFORE_STALE} days of inactivity.

It will be automatically closed in ${DAYS_BEFORE_CLOSE} days if no further activity occurs.
If this is still relevant, please leave a comment or update it to keep it open.`,
  'close': `This pull request has been automatically closed after ${DAYS_BEFORE_CLOSE} days of inactivity
following its stale status.

If this is still relevant, feel free to reopen it or leave a comment
with additional details so we can continue the discussion.`,
  'close-flagged': `This pull request was automatically closed after ${DAYS_BEFORE_CLOSE_FLAGGED} days of inactivity.
If you're a Node.js triager or collaborator and think this pull request should remain open,
please remove the \`agentscan:automated-account\` or \`agentscan:community-flagged\`
label (or both) and reopen it.`,
};

const QUERY = `
  query($owner: String!, $name: String!, $endCursor: String) {
    repository(owner: $owner, name: $name) {
      pullRequests(states: OPEN, first: 25, after: $endCursor, orderBy: { field: CREATED_AT, direction: ASC }) {
        pageInfo { hasNextPage endCursor }
        nodes {
          number
          createdAt
          labels(first: 100) { nodes { name } }
          timelineItems(last: 100, itemTypes: [
            ISSUE_COMMENT, PULL_REQUEST_REVIEW, PULL_REQUEST_COMMIT, HEAD_REF_FORCE_PUSHED_EVENT,
            REOPENED_EVENT, READY_FOR_REVIEW_EVENT, LABELED_EVENT, UNLABELED_EVENT
          ]) {
            pageInfo { hasPreviousPage }
            nodes {
              __typename
              ... on IssueComment { createdAt actor: author { __typename login } }
              ... on PullRequestReview { createdAt actor: author { __typename login } }
              ... on PullRequestCommit { commit { committedDate } }
              ... on HeadRefForcePushedEvent { createdAt actor { __typename login } }
              ... on ReopenedEvent { createdAt actor { __typename login } }
              ... on ReadyForReviewEvent { createdAt actor { __typename login } }
              ... on LabeledEvent { createdAt actor { __typename login } label { name } }
              ... on UnlabeledEvent { createdAt actor { __typename login } label { name } }
            }
          }
        }
      }
    }
  }`;

function isAutomated(actor) {
  // The actor is null when the account has been deleted, assume it was a person.
  return actor?.__typename === 'Bot' || AUTOMATION_ACCOUNTS.includes(actor?.login);
}

function isActivity(item) {
  switch (item.__typename) {
    case 'LabeledEvent':
      return false;
    case 'UnlabeledEvent':
      return item.label.name === STALE_LABEL && !isAutomated(item.actor);
    default:
      return !isAutomated(item.actor);
  }
}

function getTime(item) {
  return Date.parse(item.createdAt ?? item.commit.committedDate);
}

export function getAction(pullRequest, now = Date.now()) {
  const labels = pullRequest.labels.nodes.map(({ name }) => name);
  if (labels.includes(EXEMPT_LABEL)) return null;

  // GitHub may return null for items the token can't read.
  const items = pullRequest.timelineItems.nodes.filter(Boolean);
  const activity = items.filter(isActivity).map(getTime);
  if (pullRequest.timelineItems.pageInfo.hasPreviousPage && items.length !== 0) {
    // Older items are unknown, assume there was activity right before the ones we have.
    activity.push(Math.min(...items.map(getTime)));
  }
  const lastActivity = Math.max(Date.parse(pullRequest.createdAt), ...activity);

  if (FLAGGED_LABELS.some((label) => labels.includes(label))) {
    return now - lastActivity >= DAYS_BEFORE_CLOSE_FLAGGED * DAY ? 'close-flagged' : null;
  }

  if (!labels.includes(STALE_LABEL)) {
    return now - lastActivity >= DAYS_BEFORE_STALE * DAY ? 'mark' : null;
  }

  const markedAt = items.findLast((item) =>
    item.__typename === 'LabeledEvent' && item.label.name === STALE_LABEL);
  // More than 100 items since it was marked, let a person decide.
  if (markedAt === undefined) return null;
  if (lastActivity > getTime(markedAt)) return 'unmark';
  return now - getTime(markedAt) >= DAYS_BEFORE_CLOSE * DAY ? 'close' : null;
}

function gh(...args) {
  return execFileSync('gh', args, {
    encoding: 'utf8',
    maxBuffer: Infinity,
    stdio: ['ignore', 'pipe', 'inherit'],
  });
}

function performAction(action, number, repo) {
  switch (action) {
    case 'mark':
      // Comment first, so a pull request is never closed without a warning.
      gh('pr', 'comment', number, '--repo', repo, '--body', MESSAGES[action]);
      gh('pr', 'edit', number, '--repo', repo, '--add-label', STALE_LABEL);
      break;
    case 'unmark':
      gh('pr', 'edit', number, '--repo', repo, '--remove-label', STALE_LABEL);
      break;
    case 'close':
    case 'close-flagged':
      gh('pr', 'close', number, '--repo', repo, '--comment', MESSAGES[action]);
      break;
  }
}

async function main() {
  const dryRun = process.argv.includes('--dry-run');
  const repo = process.env.GITHUB_REPOSITORY;
  const [owner, name] = repo.split('/');

  const pages = JSON.parse(gh('api', 'graphql', '--paginate', '--slurp',
                              '-f', `query=${QUERY}`, '-f', `owner=${owner}`, '-f', `name=${name}`));
  const actions = pages
    .flatMap(({ data }) => data.repository.pullRequests.nodes)
    .map((pullRequest) => ({ number: `${pullRequest.number}`, action: getAction(pullRequest) }))
    .filter(({ action }) => action !== null);

  console.log(`${actions.length} pull request(s) need an action`);
  for (const { number, action } of dryRun ? actions : actions.slice(0, MAX_ACTIONS_PER_RUN)) {
    console.log(`${action}: https://github.com/${repo}/pull/${number}`);
    if (dryRun) continue;
    try {
      performAction(action, number, repo);
    } catch (err) {
      // Keep going, the next run retries this one.
      console.error(`::error::Failed to ${action} #${number}: ${err.message}`);
      process.exitCode = 1;
    }
    // Avoid GitHub's secondary rate limit for creating content.
    await sleep(1000);
  }
}

if (import.meta.url === pathToFileURL(process.argv[1]).href) {
  await main();
}
