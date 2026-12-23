"""Tests tools/release-notes.sh, which otherwise runs only on a tag push."""

import os
import re
import subprocess
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "release-notes.sh"


def test_release_notes_list_the_commits_since_the_previous_tag(tmp_path):
    # Built from scratch so that the machine's git settings (commit signing,
    # hooks) and the CI's GITHUB_* variables cannot change the result.
    env = {
        "PATH": os.environ["PATH"],
        "GIT_CONFIG_GLOBAL": os.devnull,
        "GIT_CONFIG_NOSYSTEM": "1",
        "GIT_AUTHOR_NAME": "test",
        "GIT_AUTHOR_EMAIL": "test@example.com",
        "GIT_COMMITTER_NAME": "test",
        "GIT_COMMITTER_EMAIL": "test@example.com",
    }

    def run(*args):
        return subprocess.run(
            args,
            cwd=tmp_path,
            env=env,
            check=True,
            capture_output=True,
            text=True,
        ).stdout

    def listed_subjects(tag):
        notes = run(str(SCRIPT), tag)
        return re.findall(r"^- (.*) \([0-9a-f]+\)$", notes, re.MULTILINE)

    run("git", "init", "--quiet")
    for subject, tag in [("one", "v1"), ("two", None), ("three", "v2")]:
        run("git", "commit", "--quiet", "--allow-empty", "-m", subject)
        if tag:
            run("git", "tag", tag)

    assert listed_subjects("v1") == ["one"]
    assert listed_subjects("v2") == ["two", "three"]
