#!/usr/bin/env python3
"""Fail closed unless GitHub protects the exact release ref and signing job."""
import json
import fnmatch
import os
import re
import subprocess
import urllib.request


def main():
    ref = os.environ["GITHUB_REF"]
    sha = os.environ["GITHUB_SHA"]
    repository = os.environ["GITHUB_REPOSITORY"]
    if (os.environ["GITHUB_EVENT_NAME"] != "push" or
        os.environ.get("GITHUB_REF_PROTECTED") != "true" or
        not re.fullmatch(r"refs/tags/v[0-9]+\.[0-9]+\.[0-9]+", ref)):
        raise SystemExit("OTA signing requires a protected semantic-version tag push")
    owner = repository.split("/", 1)[0].casefold()
    if any(os.environ.get(field, "").casefold() != owner
           for field in ("GITHUB_ACTOR", "OTA_TRIGGERING_ACTOR")):
        raise SystemExit("Only the repository owner may request or rerun OTA signing")
    if subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip() != sha:
        raise SystemExit("Checkout does not match the workflow SHA")
    subprocess.run(["git", "merge-base", "--is-ancestor", sha, "origin/main"], check=True)

    def get(path):
        request = urllib.request.Request(
            f"https://api.github.com/repos/{repository}/{path}",
            headers={"Authorization": "Bearer " + os.environ["GH_TOKEN"],
                     "Accept": "application/vnd.github+json"})
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.load(response)

    tag = ref.removeprefix("refs/tags/")
    rules = set()
    for summary in get("rulesets?targets=tag&per_page=100"):
        if summary["enforcement"] != "active":
            continue
        if summary["source_type"] != "Repository":
            continue
        ruleset = get(f"rulesets/{int(summary['id'])}")
        condition = ruleset["conditions"]["ref_name"]
        def matches(pattern):
            # GitHub's wildcard does not match path separators. Match the
            # tag name after stripping the exact ref prefix.
            return pattern == "~ALL" or (
                pattern.startswith("refs/tags/") and
                fnmatch.fnmatchcase(tag, pattern.removeprefix("refs/tags/"))
            )
        if (ruleset["target"] == "tag" and
            any(matches(pattern) for pattern in condition["include"]) and
            not any(matches(pattern) for pattern in condition["exclude"])):
            rules.update(rule["type"] for rule in ruleset["rules"])
    if not {"creation", "update", "deletion"} <= rules:
        raise SystemExit("OTA release tag requires active creation, update and deletion rules")
    branch = get("branches/main")
    if not branch["protected"]:
        raise SystemExit("OTA signing requires a protected main branch")
    main_rules = get("rules/branches/main?per_page=100")
    required_checks = {
        check["context"]
        for rule in main_rules if rule["type"] == "required_status_checks"
        for check in rule["parameters"]["required_status_checks"]
        if check.get("integration_id") == 15368  # GitHub Actions
    }
    if not {"host", "firmware (base)", "firmware (industrial)", "analysis"} <= required_checks:
        raise SystemExit("Main ruleset must require the GitHub Actions host, firmware and analysis checks")
    environment = get("environments/ota-release-signing")
    policy = environment.get("deployment_branch_policy") or {}
    if (not policy.get("custom_branch_policies") or
        not any(rule["type"] == "required_reviewers" and rule.get("reviewers")
                for rule in environment["protection_rules"])):
        raise SystemExit("OTA signing Environment requires reviewers and selected tags")
    policies = get("environments/ota-release-signing/deployment-branch-policies")
    rules = policies["branch_policies"]
    if (policies["total_count"] != len(rules) or not rules or
        any(rule.get("type") != "tag" or rule["name"] not in (tag, "v*") for rule in rules)):
        raise SystemExit("OTA signing Environment must select only release tags")


if __name__ == "__main__":
    main()
