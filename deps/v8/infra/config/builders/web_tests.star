# Copyright 2026 the V8 project authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.

load("//lib/builders.star", "presubmit_builder")

presubmit_builder(
    "WebTests Presubmit",
    "web_tests.try",
    timeout = 900,
    console = "web_tests",
    dimensions = {
        "cores": "8",
        "cpu": "x86-64",
        "os": "Ubuntu-24.04",
    },
)

luci.cq_group(
    name = "web-tests-main-cq",
    watch = cq.refset(
        repo = "https://chromium.googlesource.com/chromium/web-tests",
        refs = ["refs/heads/main"],
    ),
    acls = [
        acl.entry(
            [acl.CQ_COMMITTER],
            groups = [
                "project-chromium-submit-access",
            ],
        ),
        acl.entry(
            [acl.CQ_DRY_RUNNER],
            groups = [
                "project-chromium-tryjob-access",
            ],
        ),
    ],
    verifiers = [
        luci.cq_tryjob_verifier(
            builder = "web_tests.try/WebTests Presubmit",
            disable_reuse = True,
        ),
    ],
)
