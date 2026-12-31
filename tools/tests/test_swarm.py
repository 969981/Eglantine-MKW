#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

import contextlib
import importlib.util
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit
from urllib.request import url2pathname

SPEC = importlib.util.spec_from_file_location("swarm", Path(__file__).resolve().parent.parent / "swarm.py")
swarm = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(swarm)
RUN = "123456789abc"
NOW = 1800000000


def task(number, parent=None):
    return dict(number=number, title=f"Task {number}", url=f"private/{number}",
                parent=dict(number=parent, repository=dict(nameWithOwner=swarm.TRACKER)) if parent else None,
                state="OPEN", status="Ready", item=f"item-{number}", priority="P2",
                updated=swarm.timestamp(NOW - 100), assignees=dict(nodes=[]), labels=dict(nodes=[]),
                issueDependenciesSummary=dict(blockedBy=0), linkedBranches=dict(totalCount=0),
                closedByPullRequestsReferences=dict(totalCount=0))


def message(number, author, kind="REQUEST", run="abc", target=RUN, **fields):
    return dict(user=dict(login=author), id=number, updated_at=swarm.timestamp(NOW),
                created_at=swarm.timestamp(NOW),
                issue_url=f"https://api.github.com/{swarm.REPO}/issues/8",
                body=f"[{kind}] Eglantine swarm\n\n" + json.dumps(dict(run=run, to=target, **fields)))


class SwarmTest(unittest.TestCase):
    def setUp(self):
        self.board = object.__new__(swarm.Board)
        self.board.fetched = NOW
        self.board.login = "one"
        self.board.permission = "WRITE"
        self.board.project = dict(number=7, viewerCanUpdate=True, shortDescription="Test", readme="Private")
        self.info = dict(area="NVN", owner="one", run=RUN, agent="Codex", joined=swarm.timestamp(NOW - 90),
                         seen=swarm.timestamp(NOW), state="idle", checked_in=swarm.timestamp(NOW - 90))
        self.board.sessions = {RUN: ({}, self.info)}
        self.board.issues = {1: dict(task(1), title="NVN Swarm", status="Area"),
                             5: task(5, 1), 8: task(8, 5),
                             10: dict(task(10), title="UI Swarm", status="Area")}
        self.stack = contextlib.ExitStack()
        self.addCleanup(self.stack.close)
        self.output = self.stack.enter_context(patch.object(swarm, "emit"))
        self.shell = self.stack.enter_context(patch.object(swarm.subprocess, "run",
                                                           side_effect=AssertionError("Unexpected process")))
        self.stack.enter_context(patch.object(swarm.time, "time", return_value=NOW))

    def test_refuse_public_and_external_transports_before_calling_gh(self):
        for target in ("repos/Eglantine-Community/Eglantine/issues", "https://relay.invalid/events"):
            with self.subTest(target=target), self.assertRaises(swarm.Refused):
                swarm.api(target, {"body": "private"})
        self.shell.assert_not_called()

    def test_private_scope_required_for_join(self):
        project = dict(title=swarm.PROJECT, public=False, closed=False, owner=dict(login="other"))
        repo = dict(nameWithOwner=swarm.TRACKER, isPrivate=True, viewerPermission="WRITE",
                    projectsV2=dict(nodes=[project]))
        for public_repo, public_project in [(True, False), (False, True), (False, False)]:
            repo["isPrivate"] = not public_repo
            project["public"] = public_project
            with patch.object(swarm, "graph", return_value=dict(viewer=dict(login="one"), repository=repo)):
                with self.assertRaises(swarm.Refused):
                    swarm.main(["join", "NVN"])

    def test_identity_is_the_draft_creator(self):
        draft = dict(title="[Swarm] NVN", body=json.dumps(dict(self.info, owner="two")),
                     creator=dict(login="one"), createdAt="then", updatedAt="now")
        self.assertEqual(swarm.session_info(dict(content=draft))["owner"], "one")
        draft["body"] = "unrelated text"
        self.assertIsNone(swarm.session_info(dict(content=draft)))

    def test_only_the_private_linked_project_is_paged(self):
        project = dict(id="private", title=swarm.PROJECT, public=False, closed=False,
                       owner=dict(login=swarm.TRACKER.split("/")[0]))
        repo = dict(nameWithOwner=swarm.TRACKER, isPrivate=True, viewerPermission="READ",
                    projectsV2=dict(nodes=[project, dict(project, id="unrelated", title="Other")]))
        lookup = dict(viewer=dict(login="one"), repository=repo)
        items = dict(nodes=[], pageInfo=dict(hasNextPage=True, endCursor="next"))
        page = dict(node=dict(project, items=items))
        changed = dict(node=dict(project, public=True, items=items))
        with patch.object(swarm, "graph", side_effect=[lookup, page, changed]) as graph:
            with self.assertRaises(swarm.Refused):
                swarm.main(["dashboard", "--html"])
        self.assertNotIn("items(", graph.call_args_list[0].args[0])
        self.assertEqual([call.kwargs for call in graph.call_args_list[1:]],
                         [dict(project="private", cursor=None), dict(project="private", cursor="next")])

    def test_other_developers_session_is_read_only(self):
        self.info["owner"] = "two"
        with self.assertRaises(swarm.Refused):
            self.board.leave(RUN)
        with self.assertRaises(swarm.Refused):
            swarm.run_issue(self.board, RUN, 8)

    def test_nested_area_priority_and_stale_presence(self):
        self.board.issues[8]["priority"] = "P0"
        self.info.update(joined=swarm.timestamp(NOW - 1200), checked_in=swarm.timestamp(NOW - swarm.STALE))
        result = self.board.describe("nvn")
        self.assertFalse(result["online"])
        self.assertEqual(result["overdue"][0]["due"], swarm.timestamp(NOW))
        self.assertEqual([row["number"] for row in result["issues"]], [8, 1, 5])
        with self.assertRaises(swarm.Refused):
            swarm.run_issue(self.board, RUN, 10)
        self.board.issues[5]["parent"]["number"] = 8
        self.assertIsNone(self.board.area(8))

    def test_checkin_preserves_task_and_listener_cannot_report_for_agent(self):
        self.info.update(task=8, scope="Measure")
        draft = dict(id="draft", title="[Swarm] NVN", body=json.dumps(self.info))
        self.board.sessions[RUN][0]["content"] = draft
        with patch.object(swarm, "Board", return_value=self.board), patch.object(swarm, "graph") as graph:
            swarm.main(["checkin", RUN, "--state", "testing", "--detail", "Comparing results"])
            update = graph.call_args.kwargs["input"]
            self.assertEqual(update["draftIssueId"], "draft")
            self.assertEqual(json.loads(update["body"]), dict(self.info, state="testing",
                             checked_in=swarm.timestamp(NOW), detail="Comparing results"))
            self.board.heartbeat(RUN)
            self.assertEqual(set(graph.call_args.kwargs["input"]), {"draftIssueId", "title"})
            self.info["owner"] = "someone-else"
            with self.assertRaises(swarm.Refused):
                swarm.main(["checkin", RUN, "--state", "idle"])
            self.assertEqual(graph.call_count, 2)

    def test_legacy_and_invalid_checkins_expire_despite_recent_listener(self):
        self.info.update(joined=swarm.timestamp(NOW - 1200), task=8)
        for value in (None, [], "invalidZ", "2026-01-01Z", swarm.timestamp(NOW + 86400)):
            with self.subTest(checked_in=value):
                self.info["checked_in"] = value
                result = self.board.describe()
                self.assertFalse(result["online"])
                self.assertIsNone(result["overdue"][0]["checked_in"])
                self.assertIsNone(result["overdue"][0]["state"])
                self.assertEqual(result["overdue"][0]["task"], 8)
        self.info.update(swarm.report("blocked", "Waiting for a capture"))
        self.assertEqual(self.board.describe()["online"][0]["state"], "blocked")

    def test_checkin_reminder_rearms_after_a_report_and_repeats_if_ignored(self):
        self.info.update(joined=swarm.timestamp(NOW), checked_in=swarm.timestamp(NOW))

        def poll(seconds, previous):
            return swarm.changes(self.board, self.info, NOW, previous, [], NOW + seconds)

        events, previous = poll(839, {})
        self.assertFalse(events)
        events, previous = poll(840, previous)
        self.assertEqual(events, [dict(action="checkin", due=swarm.timestamp(NOW + 900))])
        events, previous = poll(900, previous)
        self.assertFalse(events)
        events, previous = poll(1740, previous)
        self.assertEqual(events[0]["action"], "checkin")
        self.info.update(checked_in=swarm.timestamp(NOW + 1750))
        events, previous = poll(1800, previous)
        self.assertFalse(events)
        self.assertNotIn("checkin", previous)
        events, _ = poll(2590, previous)
        self.assertEqual(events[0]["due"], swarm.timestamp(NOW + 2650))

    def test_default_watch_prompts_before_timeout_despite_heartbeats(self):
        self.info.update(joined=swarm.timestamp(NOW), checked_in=swarm.timestamp(NOW))
        clock = NOW

        def advance(seconds):
            nonlocal clock
            clock += seconds

        with tempfile.TemporaryDirectory() as folder, patch.object(swarm, "local", return_value=folder), \
                patch.object(swarm, "Board", return_value=self.board), patch.object(swarm, "api", return_value=[]), \
                patch.object(swarm.time, "time", side_effect=lambda: clock), \
                patch.object(swarm.time, "monotonic", side_effect=lambda: clock), \
                patch.object(swarm.time, "sleep", side_effect=advance), patch.object(self.board, "heartbeat") as beat:
            swarm.watch(self.board, swarm.arguments(["watch", RUN, "--until-event"]))
            self.assertEqual(beat.call_count, 2)
            self.assertEqual(clock, NOW + 840)
            self.output.assert_called_once_with(dict(run=RUN, events=[
                dict(action="checkin", due=swarm.timestamp(NOW + 900))]))

    def test_watch_until_event_returns_for_checkin_and_once_does_not_replay(self):
        self.info.update(joined=swarm.timestamp(NOW - 841), checked_in=swarm.timestamp(NOW - 841))
        with tempfile.TemporaryDirectory() as folder, patch.object(swarm, "local", return_value=folder), \
                patch.object(swarm, "api", return_value=[]), patch.object(swarm.time, "sleep",
                    side_effect=AssertionError("Watcher missed check-in")):
            swarm.save_cursor(Path(folder) / RUN, dict(since=NOW, seen={}))
            swarm.watch(self.board, swarm.arguments(["watch", RUN, "--until-event"]))
            swarm.watch(self.board, swarm.arguments(["watch", RUN, "--once"]))
            self.output.assert_called_once_with(dict(run=RUN, events=[
                dict(action="checkin", due=swarm.timestamp(NOW + 59))]))

    def test_peers_see_expiration_and_recovery_even_when_listener_runs(self):
        peer = dict(self.info, run="peer", joined=swarm.timestamp(NOW - 1200),
                    checked_in=swarm.timestamp(NOW - 899))
        self.board.sessions["peer"] = ({}, peer)
        _, previous = swarm.changes(self.board, self.info, NOW, {}, [], NOW)
        events, previous = swarm.changes(self.board, self.info, NOW, previous, [], NOW + 1)
        self.assertEqual(events, [dict(offline="peer")])
        peer.update(checked_in=swarm.timestamp(NOW + 2))
        events, _ = swarm.changes(self.board, self.info, NOW, previous, [], NOW + 2)
        self.assertEqual(events, [dict(online="peer", task=None)])

    def test_claims_are_bound_to_author_and_run(self):
        history = [message(1, "one", "CLAIM"), message(2, "two", "RELEASE")]
        self.assertEqual(swarm.active_claims(history), {("one", "abc")})
        self.assertFalse(swarm.active_claims(history + [message(3, "one", "RELEASE")]))
        with self.assertRaises(swarm.Refused):
            swarm.active_claims([dict(history[0], body="Claimed by another developer")])

    def test_ineligible_work(self):
        for override in [dict(status="Area"), dict(status="Backlog"), dict(assignees=dict(nodes=[dict(login="two")])),
                         dict(closedByPullRequestsReferences=dict(totalCount=1)),
                         dict(linkedBranches=dict(totalCount=1)), dict(issueDependenciesSummary=dict(blockedBy=1)),
                         dict(labels=dict(nodes=[dict(name="watchlist")]))]:
            with self.subTest(override=override), self.assertRaises(swarm.Refused):
                swarm.check_ready(dict(task(8), **override))

    def test_branch_numbers_are_not_automatically_issue_references(self):
        timeline = dict(nodes=[], pageInfo=dict(hasNextPage=False))
        data = dict(repository=dict(isEmpty=True, issue=dict(timelineItems=timeline)))
        with patch.object(swarm, "graph", return_value=data), patch.object(swarm, "api") as api:
            api.return_value = [dict(name="integration/perf-batch-5"), dict(name="feature/51-elsewhere")]
            swarm.check_remote(5, "feat/replay")
            for branch in ("feat/replay", "5-replay", "fix/5-replay", "feat/issue-5", "swarm/5"):
                api.return_value = [dict(name=branch)]
                with self.subTest(branch=branch), self.assertRaises(swarm.Refused):
                    swarm.check_remote(5, "feat/replay")

    def test_guard_collision_stops_second_writer(self):
        with patch.object(swarm, "api", side_effect=swarm.Unavailable("422")) as api:
            with self.assertRaises(swarm.Refused), swarm.exclusive("issue-8"):
                self.fail("Both writers entered")
            self.assertEqual(api.call_count, 1)

    def exercise_claim(self, interfere=False):
        history = []
        issue = self.board.issues[8]

        def request(path, payload=None, method=None, **kwargs):
            if path.endswith("/comments?per_page=100"):
                return history
            if path.endswith("/comments"):
                history.append(dict(body=payload["body"], user=dict(login="one")))
            elif path.endswith("/assignees"):
                self.assertEqual(payload, {"assignees": ["one"]})
                assignees = [] if method == "DELETE" else [dict(login="one")]
                issue["assignees"]["nodes"] = [dict(login="two")] if interfere else assignees
            else:
                self.fail(path)

        def field(item, name, value):
            self.assertEqual((item, name), ("item-8", "Status"))
            issue["status"] = value

        self.stack.enter_context(patch.object(swarm, "check_remote"))
        self.stack.enter_context(patch.object(swarm, "exclusive", side_effect=lambda name: contextlib.nullcontext()))
        self.stack.enter_context(patch.object(swarm, "api", side_effect=request))
        self.stack.enter_context(patch.object(swarm, "local", return_value="abc123"))
        self.stack.enter_context(patch.object(swarm, "Board", return_value=self.board))
        self.stack.enter_context(patch.object(self.board, "field", side_effect=field))
        self.stack.enter_context(patch.object(self.board, "heartbeat",
                                              side_effect=lambda run, **fields: self.info.update(fields)))
        args = swarm.arguments(["claim", RUN, "8", "--branch", "feat/replay", "--scope", "replay"])
        swarm.claim(self.board, args)
        return history

    def test_claim_and_release(self):
        history = self.exercise_claim()
        self.assertEqual(swarm.active_claims(history), {("one", RUN)})
        self.assertEqual(swarm.owners(self.board.issues[8]), ["one"])
        self.assertEqual(self.board.issues[8]["status"], "In progress")
        self.assertEqual(self.info["task"], 8)
        self.assertEqual(self.info["state"], "working")
        with self.assertRaises(swarm.Refused):
            self.board.leave(RUN)
        args = swarm.arguments(["release", RUN, "--status", "Blocked", "--remaining", "Test"])
        swarm.release(self.board, args)
        self.assertFalse(swarm.active_claims(history))
        self.assertFalse(swarm.owners(self.board.issues[8]))
        self.assertEqual(self.board.issues[8]["status"], "Blocked")
        self.assertIsNone(self.info["task"])
        self.assertEqual(self.info["state"], "idle")

    def test_assignment_race_never_unassigns_the_other_human(self):
        with self.assertRaisesRegex(swarm.Refused, "Another developer"):
            self.exercise_claim(interfere=True)
        self.assertEqual(swarm.owners(self.board.issues[8]), ["two"])
        self.assertIsNone(self.info.get("task"))

    def test_never_remove_another_guard(self):
        with patch.object(swarm, "api", side_effect=[dict(id=1), dict(id=2)]) as api:
            with swarm.exclusive("issue-8"):
                pass
            self.assertEqual(api.call_count, 2)

    def test_discovery_is_native_unclaimed_and_private(self):
        calls = []

        def request(path, payload=None, **kwargs):
            calls.append((path, payload))
            return {
                swarm.REPO + "/issues?state=all&per_page=100": [],
                swarm.REPO + "/issues/8": dict(state="open", id=888),
                swarm.REPO + "/issues": dict(number=12, id=1234, html_url="private/12", node_id="node12"),
                swarm.REPO + "/issues/12/parent": dict(id=888),
                swarm.REPO + "/issues/8/dependencies/blocked_by": {},
            }[path]

        args = swarm.arguments(["discover", RUN, "8", "--title", "New problem", "--evidence", "Measured",
                                "--next-step", "Verify", "--blocks-parent"])
        with patch.object(swarm, "exclusive", return_value=contextlib.nullcontext()), \
                patch.object(swarm, "api", side_effect=request), patch.object(self.board, "attach") as attach:
            swarm.discover(self.board, args)
        self.assertEqual(calls[2][1]["parent_issue_id"], 888)
        self.assertIn("AI assistance", calls[2][1]["body"])
        self.assertNotIn("assignees", calls[2][1])
        attach.assert_called_once_with("node12", "Backlog", "P2")
        self.assertEqual(calls[-1][1], dict(issue_id=1234))

    def test_duplicate_is_not_posted(self):
        existing = [dict(title="Render - sync", html_url="private/12")]
        with patch.object(swarm, "exclusive", return_value=contextlib.nullcontext()), \
                patch.object(swarm, "api", return_value=existing) as api:
            with self.assertRaisesRegex(swarm.Refused, "duplicate"):
                swarm.create_issue(self.board, "RENDER sync!", "Details", 5)
            self.assertEqual(api.call_count, 1)

    def test_routing_and_resume(self):
        feed = [message(1, "two"), message(2, "two", target="three"),
                message(3, "one", run=RUN), message(4, "two", "NO REPLY"),
                dict(message(5, "two"), issue_url="issues/10"), dict(message(6, "one"), body="Human update")]
        events, seen = swarm.changes(self.board, self.info, NOW - 1, {}, feed, NOW)
        self.assertEqual([e["comment"] for e in events], [1, 6])
        events, _ = swarm.changes(self.board, self.info, NOW, seen, feed, NOW)
        self.assertEqual(events, [])

    def test_new_task_between_different_poll_intervals(self):
        self.board.issues[8]["updated"] = swarm.timestamp(NOW - 20)
        events, seen = swarm.changes(self.board, self.info, NOW - 15, {}, [], NOW, NOW - 30)
        self.assertEqual([e["issue"] for e in events], [8])
        self.board.issues[8]["status"] = "In progress"
        events, _ = swarm.changes(self.board, self.info, NOW, seen, [], NOW)
        self.assertEqual([e["status"] for e in events], ["In progress"])

    def test_late_comment_is_delivered_once_after_reconnect(self):
        feed = [dict(message(1, "two"), updated_at=swarm.timestamp(NOW - 2))]
        events, seen = swarm.changes(self.board, self.info, NOW, {}, feed, NOW)
        self.assertEqual([e["comment"] for e in events], [1])
        events, _ = swarm.changes(self.board, self.info, NOW, seen, feed, NOW)
        self.assertEqual(events, [])

    def test_watch_never_persists_message_bodies_or_replays_read_events(self):
        args = swarm.arguments(["watch", RUN, "--once"])
        with tempfile.TemporaryDirectory() as folder, patch.object(swarm, "local", return_value=folder), \
                patch.object(swarm, "api", return_value=[message(100, "two")]):
            swarm.watch(self.board, args)
            swarm.watch(self.board, args)
            self.assertEqual(self.output.call_count, 1)
            self.assertNotIn("REQUEST", (Path(folder) / RUN).read_text())

    def dashboard(self, *args, feed=()):
        output = io.StringIO()
        with patch.object(swarm, "Board", return_value=self.board), contextlib.redirect_stdout(output), \
                patch.object(swarm, "api", return_value=feed) as api:
            swarm.main(["dashboard", "--html", *args])
            api.assert_called_once_with(f"{swarm.REPO}/issues/comments?per_page=100", pages=True)
        return output.getvalue()

    def test_dashboard_groups_sessions_and_preserves_offline_assignments(self):
        self.board.permission = "READ"
        self.board.project["viewerCanUpdate"] = False
        self.info.update(task=8, scope="Measure timing")
        self.board.sessions["other"] = ({}, dict(self.info, run="other", task=None, available="Testing"))
        self.board.sessions["old"] = ({}, dict(self.info, run="old", joined=swarm.timestamp(NOW - 1200),
                                               checked_in=swarm.timestamp(NOW - swarm.STALE)))
        self.board.issues[8]["assignees"]["nodes"] = [dict(login="one")]
        self.board.issues[5]["assignees"]["nodes"] = [dict(login="offline-user")]
        self.board.issues[5]["issueDependenciesSummary"]["blockedBy"] = 1
        page = self.dashboard("NVN")
        active, late = page.split('<details class="late">')
        self.assertEqual(active.count("<article "), 1)
        self.assertEqual(active.count('<details class="run '), 2)
        self.assertEqual(late.count('<details class="run '), 1)
        self.assertIn("1 overdue", active)
        for expected in ("1 developer online", "2 sessions", "2 open tasks", "Measure timing",
                         "offline-user", "1 blocker", "<small>Ready</small>#8 Task 8", "Testing"):
            self.assertIn(expected, page)
        for absent in ('http-equiv="refresh"', "UI Swarm", "Private</", "<script"):
            self.assertNotIn(absent, page)
        self.shell.assert_not_called()

    def test_dashboard_escapes_tracker_text_and_checks_assignment(self):
        self.info.update(task=5, available="<script>alert(1)</script>", branch="test&demo")
        self.board.issues[5].update(title="<fake>", url="https://unrelated.invalid")
        page = self.dashboard()
        self.assertIn("Check claim", page)
        self.assertIn("&lt;script&gt;", page)
        self.assertIn("test&amp;demo", page)
        self.assertIn("#5 &lt;fake&gt;", page)
        self.assertNotIn("unrelated.invalid", page)
        self.assertNotIn("<script>", page)
        self.assertNotIn("src=", page)

    def test_dashboard_handles_empty_area(self):
        page = self.dashboard("UI")
        self.assertIn("0 developers online", page)
        self.assertIn("0 open tasks", page)
        self.assertNotIn("<article ", page)
        self.assertNotIn("<li ", page)
        self.assertIn("No messages in this view.", page)

    def test_dashboard_full_messages_and_authority(self):
        self.info.update(state="testing", detail="Comparing <cases> & timings")
        feed = [message(1, "two", run=RUN, developer="forged-login", agent="forged-client",
                        detail="Line one\n</p><script>alert(1)</script>"),
                dict(message(2, "one"), body="Human note\n  with spaces"),
                message(3, "one", "CLAIM", run=RUN, target=None, scope="Check frames", branch="feat/test"),
                message(4, "one", "RELEASE", run=RUN, target=None, remaining="Retest", status="Blocked"),
                dict(message(5, "two"), created_at=swarm.timestamp(NOW - 60), body="Earlier comment")]
        page = self.dashboard(feed=feed)
        self.assertIn("Comparing &lt;cases&gt; &amp; timings", page)
        self.assertIn('class="badge testing"', page)
        self.assertIn('role="table" aria-label="Messages"', page)
        self.assertEqual(page.count('<details class="message '), len(feed))
        self.assertLess(page.index("RELEASE"), page.index("CLAIM"))
        self.assertLess(page.index("CLAIM"), page.index("Human note"))
        self.assertLess(page.index("Line one"), page.index("Earlier comment"))
        self.assertIn('role="cell">two</span><span role="cell">one<small>Codex</small>', page)
        for expected in ("Check frames", "feat/test", "Retest", "Blocked", "Everyone", "COMMENT",
                         "Human note\n  with spaces", "Line one\n&lt;/p&gt;&lt;script&gt;",
                         f"{swarm.TRACKER}/issues/8#issuecomment-1"):
            self.assertIn(expected, page)
        for unexpected in ("forged-login", "forged-client", "<script>"):
            self.assertNotIn(unexpected, page)

    def test_dashboard_limits_messages_to_project_and_area_including_closed_tasks(self):
        self.board.issues[8]["state"] = "CLOSED"
        feed = [message(1, "one", "NO REPLY", target="address", detail="Closed thread"),
                dict(message(2, "one"), issue_url="issues/10", body="Another area"),
                dict(message(3, "one"), issue_url="issues/99", body="Outside project")]
        page = self.dashboard("nvn", feed=feed)
        self.assertIn("Closed thread", page)
        self.assertIn("address", page)
        self.assertNotIn("Another area", page)
        self.assertNotIn("Outside project", page)
        self.assertIn("Another area", self.dashboard(feed=feed))

    def test_dashboard_malformed_records_are_inert(self):
        feed = [dict(message(1, "one"), body="[REQUEST] Eglantine swarm\n\ninvalid <b>"),
                message(2, "two", run=[], target={}, detail=["<img>"])]
        page = self.dashboard(feed=feed)
        self.assertIn("invalid &lt;b&gt;", page)
        self.assertIn("&lt;img&gt;", page)
        self.assertNotIn("<img>", page)

    def test_dashboard_live_refresh_stops_and_cleans_up_on_access_loss(self):
        opened = []

        def open_page(uri):
            page = Path(url2pathname(urlsplit(uri).path))
            live = page.read_text(encoding="utf-8")
            self.assertIn('http-equiv="refresh"', live)
            self.assertIn('href="paused.html#a4e564e"', live)
            paused = page.with_name("paused.html").read_text(encoding="utf-8")
            self.assertNotIn('http-equiv="refresh"', paused)
            self.assertIn('href="dashboard.html#a4e564e"', paused)
            opened.append(page)

        with patch.object(swarm, "Board", side_effect=[self.board, self.board, swarm.Refused("Private")]), \
                patch.object(swarm, "api", return_value=[]), \
                patch("webbrowser.open", side_effect=open_page), patch("time.sleep"), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(swarm.Refused):
            swarm.main(["dashboard"])
        self.assertEqual(len(opened), 1)
        self.assertFalse(opened[0].exists())
        self.assertFalse(opened[0].with_name("paused.html").exists())


if __name__ == "__main__":
    unittest.main()
