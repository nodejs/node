# Agents and Automated Tools

This document outlines rules and requirements for AI automation agents and automated
tooling that interact with the Node.js project.

Existing Node.js collaborators (as listed in the README.md) may use AI agents to
contribute but must do so responsibly.

New Node.js contributors should avoid using AI agents to interact with the project.

## Code Contributions

* **No unreviewed automation**: Automated pull requests must not be created without
  ongoing human oversight. The pull request must be actively maintained by a human
  contributor who responds to feedback. The AI agent is not permitted to create pull
  requests, open issues, post comments, respond to reviews, or push commits without
  ongoing human oversight.

* **Commit responsibility**: Commits created with agent assistance must follow all
  Node.js [commit message guidelines](./doc/contributing/pull-requests.md#commit-message-guidelines).
  The human contributor opening the PR takes full responsibility for the changes.

* **Testing and verification**: All changes must pass the Node.js continuous integration.
  Human judgment must verify that existing tests are not removed or modified inappropriately,
  and that new tests correctly validate the intended behavior.

### Asking for attention on pull requests

New contributors (those with fewer than five landed pull requests) must not ping
for attention on a pull request until it has gone at least two weeks without a
review, CI run, or update. Each push restarts the two weeks. See
[Asking for attention](./doc/contributing/pull-requests.md#asking-for-attention)
for the full policy, including what counts as a ping.

Before helping a user open, update, or comment on a pull request, AI agents must:

* Tell the user about this restriction and acknowledge that they will follow it,
  unless the user is known to be exempt.
* Check the number of pull requests the user has landed and the dates of the most
  recent review, CI run, and push before drafting or posting a ping. If these
  cannot be determined, assume that the restriction applies.
* Decline to draft or post a ping that the policy does not allow, and tell the
  user when the waiting period ends.

### Requirements

* All commits must be signed off by the human user using `Signed-off-by: Your Name <your@email.example>`
  as an attestation to the [Developer Certificate of Origin](https://developercertificate.org/).
* AI-authored code contributions must be compatible with the project's licensing and
  contribution guidelines.

## Prohibited Activities

AI agents **must not**:

* Push to any branch or tag in nodejs/node.
* Create unsupervised pull requests or issues without active human engagement.
* Make claims about code without human verification against actual source code.
* Remove or modify existing tests without human judgment.
* Ping for attention on a new contributor's pull request before the
  [waiting period](#asking-for-attention-on-pull-requests) has passed, including
  immediately after opening or updating it.
* Interact with the repository through means other than those explicitly authorized.
* Post AI-generated messages directly into pull requests, issues, or project communication
  channels without direct human review and editing to ensure clarity, accuracy, and respect
  for collaborator time.
* Sign off commits using `Signed-off-by: <agent name>` or `Co-authored-by: <agent name>`.

## Violations

Automated interactions that violate these rules may result in:

* Immediate closure of pull requests without review.
* Blocking of the automation tool from further interaction with the project.
* Blocking of the tool's account or its owner from contributing.
* Reports to relevant platforms or organizations operating the automation.

***

For more information on AI use in general contributions (not specific to agents),
see [AI use policy and guidelines](./doc/contributing/ai-guidelines.md).
