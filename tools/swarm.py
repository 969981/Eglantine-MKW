#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

import argparse
import contextlib
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import platform
import re
import secrets
import subprocess
import sys
import tempfile
import time

TRACKER = "Eglantine-Community/intern-dev-agent-tracker"
EMULATOR = "Eglantine-Community/Eglantine"
REPO = f"repos/{TRACKER}"
PROJECT = "Developer swarm"
HEARTBEAT = 300
STALE = 900
REMINDER_LEAD = 60
OVERLAP = 5
STATES = ("working", "testing", "reviewing", "waiting", "blocked", "idle")
PRIORITIES = ("P0", "P1", "P2", "P3")
MESSAGES = ("REQUEST", "DISCOVERY", "EVIDENCE", "CONFLICT", "HANDOFF", "BLOCKED", "DONE", "NO REPLY")

PROJECTS = """
query {
  viewer {login}
  repository(owner:"Eglantine-Community", name:"intern-dev-agent-tracker") {
    nameWithOwner isPrivate viewerPermission
    projectsV2(first:20) {nodes {id number title public closed readme shortDescription viewerCanUpdate
      owner {... on Organization {login}}
      fields(first:50) {nodes {... on ProjectV2SingleSelectField {id name options {id name}}}}
    }}
  }
}
"""

BOARD = """
query($project:ID!, $cursor:String) {
  node(id:$project) {... on ProjectV2 {
    public closed
    items(first:100, after:$cursor) {pageInfo {hasNextPage endCursor}
      nodes {id isArchived updatedAt
        status:fieldValueByName(name:"Status") {... on ProjectV2ItemFieldSingleSelectValue {name}}
        priority:fieldValueByName(name:"Priority") {... on ProjectV2ItemFieldSingleSelectValue {name}}
        content {
          ... on DraftIssue {id title body creator {login} createdAt updatedAt}
          ... on Issue {id number title state url parent {number repository {nameWithOwner}}
            repository {nameWithOwner} assignees(first:10) {nodes {login}}
            labels(first:30) {nodes {name}} issueDependenciesSummary {blockedBy}
            closedByPullRequestsReferences(first:1, includeClosedPrs:false) {totalCount}
            linkedBranches(first:1) {totalCount}
          }
        }
      }
    }
  }}
}
"""


class Refused(Exception):
    pass


class Unavailable(Exception):
    pass


def require(condition, message):
    if not condition:
        raise Refused(message)


def emit(data):
    print(json.dumps(data, ensure_ascii=True), flush=True)


def timestamp(seconds):
    return datetime.fromtimestamp(seconds, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def epoch(value):
    return datetime.fromisoformat(value.replace("Z", "+00:00")).timestamp()


def api(path, payload=None, method=None, pages=False):
    public_read = path == f"repos/{EMULATOR}/branches?per_page=100"
    require(path == "graphql" or path.startswith(REPO + "/") or
            (public_read and payload is None and method is None), "Refusing non-tracker destination")
    command = ["gh", "api", "--hostname", "github.com", path]
    if path != "graphql":
        command.extend(["-H", "X-GitHub-Api-Version: 2026-03-10"])
    if method:
        command.extend(["--method", method])
    if pages:
        command.extend(["--paginate", "--slurp"])
    if payload is not None:
        command.extend(["--input", "-"])
    result = subprocess.run(command, input=json.dumps(payload) if payload is not None else "",
                            capture_output=True, encoding="utf-8", timeout=45)
    if result.returncode:
        raise Unavailable(result.stderr.strip() or "GitHub request failed")
    data = json.loads(result.stdout) if result.stdout.strip() else None
    return [row for page in data for row in page] if pages else data


def graph(query, **variables):
    response = api("graphql", {"query": query, "variables": variables})
    if response.get("errors"):
        raise Unavailable(response["errors"][0]["message"])
    return response["data"]


def private_project(repo):
    require(repo and repo["nameWithOwner"] == TRACKER and repo["isPrivate"] is True,
            "Swarm requires the private tracker. Check access and visibility.")
    projects = [p for p in repo["projectsV2"]["nodes"] if p["title"] == PROJECT]
    require(len(projects) == 1 and projects[0]["public"] is False and not projects[0]["closed"]
            and projects[0]["owner"].get("login") == TRACKER.split("/")[0],
            "Expected one linked, private Developer swarm Project. Check access and project scope.")
    return projects[0]


def area_name(value):
    require(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9 ._+-]{0,47}", value), "Invalid swarm area")
    return value.strip()


def local(*command):
    try:
        result = subprocess.run(command, capture_output=True, encoding="utf-8", timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return ""
    return result.stdout.strip() if result.returncode == 0 else ""


def hardware():
    nvidia = local("nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader")
    if nvidia:
        return nvidia.splitlines()[0]
    if platform.system() == "Darwin":
        return platform.processor() or platform.machine()
    for line in local("lspci").splitlines():
        if re.search("VGA compatible controller|3D controller|Display controller", line):
            return line.split(": ", 1)[-1]
    return "unknown"


def client():
    for key, name in (("CLAUDECODE", "Claude"), ("CODEX_THREAD_ID", "Codex"), ("OPENCODE", "OpenCode")):
        if os.getenv(key):
            return name
    return "Agent"


def session_info(item):
    draft = item["content"]
    if not draft.get("title", "").startswith("[Swarm] "):
        return None
    try:
        info = json.loads(draft["body"])
        if not isinstance(info, dict) or not all(isinstance(info.get(k), str)
                                                 for k in ("run", "area", "agent")):
            return None
        if not re.fullmatch("[a-f0-9]{12}", info["run"]):
            return None
        return dict(info, owner=draft["creator"]["login"], seen=draft["updatedAt"],
                    joined=draft["createdAt"])
    except (KeyError, ValueError, TypeError):
        return None


def report(state, detail=""):
    return dict(state=state, detail=detail, checked_in=timestamp(time.time()))


def session_health(info, now):
    value = info.get("checked_in")
    if info.get("state") in STATES and isinstance(value, str) and value.endswith("Z"):
        try:
            when = epoch(value)
            if when <= now and value == timestamp(when):
                return when, when + STALE
        except (ValueError, OverflowError, OSError):
            pass
    return None, epoch(info["joined"]) + STALE


class Board:
    def __init__(self):
        self.fetched = int(time.time())
        self.sessions = {}
        self.issues = {}
        data = graph(PROJECTS)
        repo = data["repository"]
        self.login = data["viewer"]["login"]
        self.project = private_project(repo)
        self.permission = repo["viewerPermission"]
        cursor = None
        while True:
            project = graph(BOARD, project=self.project["id"], cursor=cursor)["node"]
            require(project and project["public"] is False and not project["closed"],
                    "Private swarm Project is unavailable")
            items = project["items"]
            for item in items["nodes"]:
                content = item["content"]
                if not content or item["isArchived"]:
                    continue
                if "number" in content:
                    if content["repository"]["nameWithOwner"] != TRACKER:
                        continue
                    self.issues[content["number"]] = dict(
                        content, item=item["id"], status=(item["status"] or {}).get("name"),
                        priority=(item["priority"] or {}).get("name"), updated=item["updatedAt"])
                elif "creator" in content:
                    info = session_info(item)
                    if info:
                        require(info["run"] not in self.sessions, "Conflicting presence run IDs")
                        self.sessions[info["run"]] = (item, info)
            if not items["pageInfo"]["hasNextPage"]:
                break
            cursor = items["pageInfo"]["endCursor"]

    def writable(self):
        require(self.project["viewerCanUpdate"] and self.permission in ("WRITE", "MAINTAIN", "ADMIN"),
                "Write access to both the tracker and its private Project is required")

    def session(self, run):
        self.writable()
        require(run in self.sessions, "Unknown or ended run. Join the swarm first.")
        info = self.sessions[run][1]
        require(info["owner"] == self.login, "This session belongs to a different developer")
        return info

    def area(self, number):
        visited = set()
        while number in self.issues and number not in visited:
            visited.add(number)
            issue = self.issues[number]
            if issue["status"] == "Area" and issue["title"].endswith(" Swarm"):
                return issue["title"][:-6]
            parent = issue["parent"]
            if not parent or parent["repository"]["nameWithOwner"] != TRACKER:
                break
            number = parent["number"]
        return None

    def root(self, name):
        roots = [n for n, issue in self.issues.items() if issue["status"] == "Area"
                 and issue["state"] == "OPEN" and (self.area(n) or "").casefold() == name.casefold()]
        require(len(roots) == 1, "Expected a single open area. See status for available areas.")
        return roots[0]

    def describe(self, area=None):
        if area:
            area = self.area(self.root(area))
        now = time.time()
        online, overdue = [], []
        for _, info in self.sessions.values():
            if area is not None and info["area"] != area:
                continue
            checked, due = session_health(info, now)
            session = dict(info, due=timestamp(due))
            if checked is None:
                session.update(checked_in=None, state=None, detail=None)
            if now >= due:
                overdue.append(session)
            else:
                online.append(session)
        tasks = []
        for n, issue in self.issues.items():
            if issue["state"] != "OPEN" or (area and self.area(n) != area):
                continue
            tasks.append(dict(number=n, title=issue["title"], status=issue["status"],
                              priority=issue["priority"], area=self.area(n), url=issue["url"],
                              owners=[a["login"] for a in issue["assignees"]["nodes"]],
                              blocked=issue["issueDependenciesSummary"]["blockedBy"]))
        return dict(description=self.project["shortDescription"], instructions=self.project["readme"],
                    online=online, overdue=overdue,
                    issues=sorted(tasks, key=lambda t: (t["priority"] or "Z", t["number"])))

    def field(self, item, name, value):
        fields = self.project["fields"]["nodes"]
        field = next((f for f in fields if f.get("name") == name), None)
        require(field, f"Missing Project field {name}")
        option = next((o["id"] for o in field["options"] if o["name"] == value), None)
        require(option, f"Missing Project option {value}")
        graph("""mutation($input:UpdateProjectV2ItemFieldValueInput!){
            updateProjectV2ItemFieldValue(input:$input){projectV2Item{id}}}""",
              input=dict(projectId=self.project["id"], itemId=item, fieldId=field["id"],
                         value={"singleSelectOptionId": option}))

    def join(self, name, agent, gpu, available):
        self.writable()
        area = self.area(self.root(name))
        run = secrets.token_hex(6)
        details = dict(run=run, area=area, agent=agent, system=platform.system(),
                       hardware=gpu or hardware(), available=available,
                       branch=local("git", "branch", "--show-current") or "detached",
                       base=local("git", "rev-parse", "--short", "HEAD"), **report("idle"))
        response = graph("""mutation($input:AddProjectV2DraftIssueInput!){
            addProjectV2DraftIssue(input:$input){projectItem{id}}}""",
                         input=dict(projectId=self.project["id"], body=json.dumps(details),
                                    title=f"[Swarm] {area} / {self.login} / {agent} / {run}"))
        item = response["addProjectV2DraftIssue"]["projectItem"]["id"]
        self.field(item, "Status", "Online")
        for delay in (0, 1, 2, 4):
            time.sleep(delay)
            if run in Board().sessions:
                break
        else:
            raise Unavailable(f"GitHub has not shown draft {run} yet. Check status before rejoining.")
        emit(dict(joined=details, developer=self.login))

    def heartbeat(self, run, **changes):
        self.session(run)
        draft = self.sessions[run][0]["content"]
        update = dict(draftIssueId=draft["id"])
        if changes:
            update["body"] = json.dumps(dict(json.loads(draft["body"]), **changes))
        else:
            update["title"] = draft["title"].split(" | ")[0] + " | " + timestamp(time.time())
        graph("""mutation($input:UpdateProjectV2DraftIssueInput!){
            updateProjectV2DraftIssue(input:$input){draftIssue{id}}}""",
              input=update)

    def checkin(self, run, state, detail):
        update = report(state, detail)
        self.heartbeat(run, **update)
        emit(dict(run=run, **update))

    def leave(self, run):
        info = self.session(run)
        require(not info.get("task"), "Release or finish your task before leaving")
        graph("""mutation($input:ArchiveProjectV2ItemInput!){
            archiveProjectV2Item(input:$input){item{id}}}""",
              input=dict(projectId=self.project["id"], itemId=self.sessions[run][0]["id"]))
        emit(dict(offline=run))

    def attach(self, node, status, priority=None):
        result = graph("""mutation($input:AddProjectV2ItemByIdInput!){
            addProjectV2ItemById(input:$input){item{id}}}""",
                       input=dict(projectId=self.project["id"], contentId=node))
        item = result["addProjectV2ItemById"]["item"]["id"]
        self.field(item, "Status", status)
        if priority:
            self.field(item, "Priority", priority)


@contextlib.contextmanager
def exclusive(name):
    label = "swarm-guard-" + name
    marker = secrets.token_hex(12)
    try:
        result = api(f"{REPO}/labels", dict(name=label, color="ededed", description=marker))
    except Unavailable as error:
        raise Refused(f"Could not reserve {label}. Re-read the tracker before retrying. {error}") from error
    try:
        yield
    finally:
        current = api(f"{REPO}/labels/{label}")
        if current["id"] == result["id"] and current["description"] == marker:
            api(f"{REPO}/labels/{label}", method="DELETE")


def create_issue(board, title, body, parent=None, priority=None, blocks_parent=False):
    board.writable()
    with exclusive("discovery"):
        issues = api(f"{REPO}/issues?state=all&per_page=100", pages=True)
        for issue in issues:
            if "pull_request" not in issue and normalized(issue["title"]) == normalized(title):
                raise Refused(f"Possible duplicate. Read {issue['html_url']} before filing.")
        fields = dict(title=title, body=body)
        if parent:
            source = api(f"{REPO}/issues/{parent}")
            require(source["state"] == "open" and "pull_request" not in source, "Parent must be an open issue")
            fields["parent_issue_id"] = source["id"]
        created = api(f"{REPO}/issues", fields)
        number = created["number"]
        emit(dict(created=created["html_url"]))
        if parent:
            actual = api(f"{REPO}/issues/{number}/parent")
            require(actual["id"] == source["id"], "GitHub did not confirm the parent. Inspect the created issue.")
        board.attach(created["node_id"], "Backlog" if parent else "Area", priority)
        if blocks_parent:
            api(f"{REPO}/issues/{parent}/dependencies/blocked_by", {"issue_id": created["id"]})


def normalized(text):
    return " ".join(re.findall(r"\w+", text.casefold()))


def create_area(board, name):
    require(board.permission in ("ADMIN", "MAINTAIN"), "Only tracker maintainers create areas")
    create_issue(board, f"{name} Swarm",
                 f"Private coordination for {name} developers. Keep this area open and unassigned.\n\n"
                 "Use native sub-issues for independent tasks. Check existing work before filing. "
                 "Include evidence and a next step. Read the Project instructions before claiming a Ready task. "
                 "Keep credentials, game data and raw logs out of the tracker.\n\n"
                 "Created with the Eglantine swarm helper and AI assistance.")


def run_issue(board, run, number):
    info = board.session(run)
    require(board.area(number) == info["area"], "Issue is outside this session's area")
    issue = board.issues[number]
    require(issue["state"] == "OPEN", "Issue is closed")
    return issue


def discover(board, args):
    parent = run_issue(board, args.run, args.parent)
    require(not args.blocks_parent or parent["status"] != "Area", "An area cannot be blocked")
    info = board.session(args.run)
    body = (f"### Evidence\n\n{args.evidence}\n\n### Next step\n\n{args.next_step}\n\n"
            f"Filed with AI assistance by {board.login} using {info['agent']} (run {args.run}).")
    create_issue(board, args.title, body, args.parent, args.priority, args.blocks_parent)


def comments(number):
    return api(f"{REPO}/issues/{number}/comments?per_page=100", pages=True)


def read_issue(number):
    issue = api(f"{REPO}/issues/{number}")
    require("pull_request" not in issue, "Expected a tracker issue")
    emit(dict(number=number, title=issue["title"], body=issue["body"], url=issue["html_url"],
              comments=[dict(id=c["id"], author=c["user"]["login"], body=c["body"],
                             updated=c["updated_at"]) for c in comments(number)]))


def record(board, run, number, kind, **fields):
    info = board.session(run)
    payload = dict(developer=board.login, agent=info["agent"], run=run, time=timestamp(time.time()),
                   **fields)
    body = f"[{kind}] Eglantine swarm\n\n" + json.dumps(payload, sort_keys=True)
    history = comments(number)
    for comment in reversed(history):
        header, values = parse_record(comment["body"])
        if comment["user"]["login"] == board.login and values.get("run") == run:
            if header == kind and all(values.get(k) == v for k, v in fields.items()):
                raise Refused("This update was already posted")
            break
    return api(f"{REPO}/issues/{number}/comments", dict(body=body))


def parse_record(body):
    header, _, data = body.partition("\n\n")
    match = re.fullmatch(r"\[([A-Z ]+)\] Eglantine swarm", header)
    if match:
        try:
            values = json.loads(data)
            if isinstance(values, dict):
                return match[1], values
        except ValueError:
            pass
    return "", {}


def dashboard_data(board, area):
    data = board.describe(area)
    feed = api(f"{REPO}/issues/comments?per_page=100", pages=True)
    messages = []
    for comment in feed:
        number = int(comment["issue_url"].rsplit("/", 1)[1])
        if number not in board.issues:
            continue
        name = board.area(number)
        if area and (name or "").casefold() != area.casefold():
            continue
        body = comment["body"]
        kind, fields = parse_record(body)
        if kind not in (*MESSAGES, "CLAIM", "RELEASE"):
            kind, fields = "COMMENT", {}
        messages.append(dict(id=comment["id"], created=comment["created_at"], area=name,
                             number=number, title=board.issues[number]["title"],
                             author=(comment["user"] or {}).get("login", "Deleted user"),
                             kind=kind, fields=fields, body=body))
    data["messages"] = sorted(messages, key=lambda m: (m["created"], m["id"]), reverse=True)
    return data


def active_claims(history):
    active = set()
    for comment in history:
        kind, data = parse_record(comment["body"])
        owner = (comment["user"]["login"], str(data.get("run", "")))
        if kind == "CLAIM":
            active.add(owner)
        elif kind == "RELEASE":
            active.discard(owner)
        elif not kind and re.search(r"(?im)^\s*(?:\[claim\]|claim(?:ed|ing)?\b|/claim\b)", comment["body"]):
            raise Refused("Check the existing manual claim with its owner")
    return active


def check_remote(number, branch):
    cursor = None
    while True:
        data = graph("""query($n:Int!, $cursor:String){
          repository(owner:"Eglantine-Community",name:"intern-dev-agent-tracker"){
            isEmpty
            issue(number:$n){
              timelineItems(first:100,after:$cursor,itemTypes:[CROSS_REFERENCED_EVENT,CONNECTED_EVENT]){
                nodes{...on CrossReferencedEvent{source{...on PullRequest{state}}}
                      ...on ConnectedEvent{subject{...on PullRequest{state}}}}
                pageInfo{hasNextPage endCursor}
              }
            }
          }
        }""", n=number, cursor=cursor)
        events = data["repository"]["issue"]["timelineItems"]
        for event in events["nodes"]:
            if (event.get("source") or event.get("subject") or {}).get("state") == "OPEN":
                raise Refused("An open pull request references this issue")
        if not events["pageInfo"]["hasNextPage"]:
            break
        cursor = events["pageInfo"]["endCursor"]
    pattern = re.compile(rf"(?:^|/|(?:^|[/_-])(?:swarm|issue)[/_-]){number}(?:$|[/_-])", re.I)
    for repo in (EMULATOR, TRACKER):
        if repo == TRACKER and data["repository"]["isEmpty"]:
            continue
        for row in api(f"repos/{repo}/branches?per_page=100", pages=True):
            name = row["name"]
            require(name != branch and not pattern.search(name), f"Check existing remote branch {name}")


def owners(issue):
    return [a["login"] for a in issue["assignees"]["nodes"]]


def check_ready(issue):
    require(issue["status"] == "Ready" and not owners(issue), "Only unassigned Ready work can be claimed")
    require(not issue["issueDependenciesSummary"]["blockedBy"], "Unfinished dependency")
    require(not issue["closedByPullRequestsReferences"]["totalCount"], "Open linked pull request")
    require(not issue["linkedBranches"]["totalCount"], "Existing linked branch")
    require(not any(l["name"].casefold() in {"watchlist", "child_of_bundle"}
                    for l in issue["labels"]["nodes"]), "Non-claimable lead")


def confirm_assignment(number, login, status):
    for delay in (0, 1, 2, 4):
        time.sleep(delay)
        board = Board()
        issue = board.issues[number]
        require(not owners(issue) or owners(issue) == [login], "Another developer is assigned")
        if owners(issue) == [login] and issue["status"] == status:
            return board
    raise Refused("GitHub did not confirm the assignment and status")


def claim(board, args):
    run, n = args.run, args.number
    require(not board.session(run).get("task"), "This run already owns a task")
    check_ready(run_issue(board, run, n))
    check_remote(n, args.branch)
    with exclusive(f"issue-{n}"):
        current = Board()
        require(not current.session(run).get("task"), "This run already owns a task")
        issue = run_issue(current, run, n)
        check_ready(issue)
        require(not active_claims(comments(n)), "Active claim found")
        me = current.login
        record(current, run, n, "CLAIM", branch=args.branch, scope=args.scope)
        try:
            require(active_claims(comments(n)) == {(me, run)}, "Conflicting claims")
            check_ready(run_issue(Board(), run, n))
            api(f"{REPO}/issues/{n}/assignees", {"assignees": [me]})
            confirm_assignment(n, me, "Ready")
            current.field(issue["item"], "Status", "In progress")
            verified = confirm_assignment(n, me, "In progress")
            final = run_issue(verified, run, n)
            require(owners(final) == [me] and final["status"] == "In progress"
                    and active_claims(comments(n)) == {(me, run)}, "Claim changed during verification")
            verified.heartbeat(run, task=n, branch=args.branch, scope=args.scope, **report("working"))
        except (Unavailable, Refused, OSError, subprocess.TimeoutExpired) as error:
            rollback = Board()
            latest = rollback.issues[n]
            if active_claims(comments(n)) == {(me, run)} and owners(latest) == [me]:
                if latest["status"] == "In progress":
                    rollback.field(issue["item"], "Status", "Ready")
                api(f"{REPO}/issues/{n}/assignees", {"assignees": [me]}, "DELETE")
            record(rollback, run, n, "RELEASE", reason="Claim verification failed")
            raise Refused(f"Claim failed. Verify tracker state before proceeding. {error}") from error
        emit(dict(claimed=n, run=run, developer=me, branch=args.branch))


def release(board, args):
    info = board.session(args.run)
    n = info.get("task")
    require(n, "No task on this run")
    with exclusive(f"issue-{n}"):
        current = Board()
        require(current.session(args.run).get("task") == n, "Session task changed")
        issue = current.issues[n]
        require(owners(issue) == [current.login] and
                active_claims(comments(n)) == {(current.login, args.run)}, "Ownership changed. Stop.")
        if args.status == "Done":
            require(issue["state"] == "CLOSED", "Verify and complete the issue before releasing as Done")
        record(current, args.run, n, "RELEASE", branch=info["branch"], status=args.status,
               commit=local("git", "rev-parse", "--short", "HEAD"), remaining=args.remaining)
        current.field(issue["item"], "Status", args.status)
        api(f"{REPO}/issues/{n}/assignees", {"assignees": [current.login]}, "DELETE")
        current.heartbeat(args.run, task=None, scope=None, **report("idle"))
        emit(dict(released=n, status=args.status))


def send(board, args):
    run_issue(board, args.run, args.number)
    require(args.kind == "NO REPLY" or args.to, "Address a developer or run, or use NO REPLY")
    response = record(board, args.run, args.number, args.kind, to=args.to, detail=args.detail)
    emit(dict(posted=response["html_url"]))


def addressed(comment, info):
    _, data = parse_record(comment["body"])
    if comment["body"].startswith("[NO REPLY]") or (data.get("run") == info["run"] and
                                                   comment["user"]["login"] == info["owner"]):
        return False
    target = data.get("to")
    return not target or target in (info["run"], info["owner"])


def changes(board, info, since, previous, feed, now, board_since=None):
    area = info["area"]
    events = []
    seen = {}
    numbers = {n for n in board.issues if board.area(n) == area}

    def observe(key, version, changed, event, start):
        seen[key] = version
        if previous.get(key) != version and (key in previous or epoch(changed) >= start):
            events.append(event)

    if board_since is None:
        board_since = since
    _, due = session_health(info, now)
    if now >= due - REMINDER_LEAD:
        reminder = int((now - due + REMINDER_LEAD) // STALE)
        seen["checkin"] = [due, reminder]
        if previous.get("checkin") != seen["checkin"]:
            events.append(dict(action="checkin", due=timestamp(due)))
    comment_since = max(epoch(info["joined"]), since - OVERLAP)
    for number in sorted(numbers):
        issue = board.issues[number]
        version = [issue["updated"], issue["status"], issue["state"], len(owners(issue))]
        observe(f"issue-{number}", version, issue["updated"],
                dict(issue=number, status=issue["status"], action="read"), board_since)
    for _, other in board.sessions.values():
        if other["run"] == info["run"] or other["area"] != area:
            continue
        checked, other_due = session_health(other, now)
        if now >= other_due:
            continue
        changed = timestamp(checked) if checked is not None else other["joined"]
        observe("run-" + other["run"], other.get("task") or 0, changed,
                dict(online=other["run"], task=other.get("task")), board_since)
    for key in previous:
        if key.startswith("run-") and key not in seen:
            events.append(dict(offline=key[4:]))
    for c in feed:
        number = int(c["issue_url"].rsplit("/", 1)[1])
        if number in numbers and addressed(c, info):
            observe(f"comment-{c['id']}", c["updated_at"], c["updated_at"],
                    dict(issue=number, comment=c["id"], action="read"), comment_since)
    return events, seen


def save_cursor(path, state):
    with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False) as handle:
        json.dump(state, handle)
    os.replace(handle.name, path)


def watch(board, args):
    folder = local("git", "rev-parse", "--git-path", "swarm")
    require(folder, "Run watch from the emulator checkout")
    folder = Path(folder)
    folder.mkdir(mode=0o700, exist_ok=True)
    cursors = {}
    for run in args.runs:
        info = board.session(run)
        path = folder / run
        state = json.loads(path.read_text()) if path.exists() else dict(since=epoch(info["joined"]), seen={})
        cursors[run] = state
    deadline = time.monotonic() + args.seconds
    refresh = time.monotonic() + 30
    backoff = 15
    while True:
        try:
            started = time.monotonic()
            now = int(time.time())
            if started >= refresh:
                board = Board()
                refresh = started + 30
            oldest = min(state["since"] for state in cursors.values())
            feed = api(f"{REPO}/issues/comments?per_page=100&since={timestamp(oldest - OVERLAP)}", pages=True)
            if any(int(c["issue_url"].rsplit("/", 1)[1]) not in board.issues for c in feed):
                board = Board()
            delivered = False
            for run, state in cursors.items():
                info = board.session(run)
                if now - epoch(info["seen"]) >= HEARTBEAT:
                    board.heartbeat(run)
                    info["seen"] = timestamp(now)
                events, seen = changes(board, info, state["since"], state["seen"], feed, time.time(),
                                       state.get("board_since"))
                if events:
                    emit(dict(run=run, events=events))
                    delivered = True
                state.update(since=now, board_since=board.fetched - OVERLAP, seen=seen)
                save_cursor(folder / run, state)
            if args.once or (delivered and args.until_event):
                return
            backoff = 15
            delay = max(0, started + 15 - time.monotonic())
        except (Unavailable, subprocess.TimeoutExpired) as error:
            if args.once or time.monotonic() + backoff >= deadline:
                raise
            print(f"GitHub unavailable. Retrying in {backoff}s. {error}", file=sys.stderr)
            delay = backoff
            backoff = min(300, backoff * 2)
            refresh = 0
        if time.monotonic() + delay >= deadline:
            return
        time.sleep(delay)


def text_value(value):
    if not value.strip() or len(value) > 500 or not value.isprintable():
        raise argparse.ArgumentTypeError("Expected 1-500 printable characters on one line")
    return value.strip()


def positive(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("Expected a positive integer")
    return number


def arguments(argv):
    parser = argparse.ArgumentParser(description="Coordinate through Eglantine's private GitHub tracker")
    commands = parser.add_subparsers(dest="command", required=True)
    status = commands.add_parser("status", help="Read Project instructions, presence and open tasks")
    status.add_argument("area", nargs="?")
    dashboard = commands.add_parser("dashboard", help="View agent health, tasks and messages privately")
    dashboard.add_argument("area", nargs="?")
    dashboard.add_argument("--html", action="store_true", help="Print a single private HTML snapshot")
    commands.add_parser("read", help="Read an issue and its conversation").add_argument("number", type=positive)
    commands.add_parser("area", help="Create an area as a maintainer").add_argument("area")
    join = commands.add_parser("join", help="Advertise this run on the private Project")
    join.add_argument("area")
    join.add_argument("--agent", type=text_value, default=client())
    join.add_argument("--hardware", type=text_value)
    join.add_argument("--available", type=text_value, default="investigation")
    checkin = commands.add_parser("checkin", help="Report this agent's current state for 15 minutes")
    checkin.add_argument("run")
    checkin.add_argument("--state", choices=STATES, required=True)
    checkin.add_argument("--detail", type=text_value)
    monitor = commands.add_parser("watch", help="Monitor one or more runs and renew presence")
    monitor.add_argument("runs", nargs="+")
    monitor.add_argument("--seconds", type=positive, default=STALE)
    monitor.add_argument("--once", action="store_true")
    monitor.add_argument("--until-event", action="store_true")
    commands.add_parser("leave", help="Archive your presence").add_argument("run")
    create = commands.add_parser("discover", help="File an independent discovery as a native sub-issue")
    create.add_argument("run")
    create.add_argument("parent", type=positive)
    create.add_argument("--title", type=text_value, required=True)
    create.add_argument("--evidence", type=text_value, required=True)
    create.add_argument("--next-step", type=text_value, required=True)
    create.add_argument("--priority", choices=PRIORITIES, default="P2")
    create.add_argument("--blocks-parent", action="store_true")
    take = commands.add_parser("claim", help="Check and claim a Ready task")
    take.add_argument("run")
    take.add_argument("number", type=positive)
    take.add_argument("--scope", type=text_value, required=True)
    take.add_argument("--branch", type=text_value, required=True)
    drop = commands.add_parser("release", help="Hand back a task with its remaining work")
    drop.add_argument("run")
    drop.add_argument("--status", choices=["Ready", "Backlog", "Blocked", "Done"], required=True)
    drop.add_argument("--remaining", type=text_value, required=True)
    message = commands.add_parser("send", help="Post an addressed coordination record")
    message.add_argument("run")
    message.add_argument("number", type=positive)
    message.add_argument("kind", choices=MESSAGES)
    message.add_argument("--to", type=text_value)
    message.add_argument("--detail", type=text_value, required=True)
    return parser.parse_args(argv)


def main(argv):
    args = arguments(argv)
    board = Board()
    if args.command == "status":
        emit(board.describe(args.area))
    elif args.command == "dashboard":
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        try:
            import swarm_dashboard
        finally:
            sys.path.pop(0)

        def snapshot():
            return dashboard_data(Board(), args.area)

        swarm_dashboard.show(dashboard_data(board, args.area), board.project["number"], TRACKER,
                             None if args.html else snapshot)
    elif args.command == "read":
        read_issue(args.number)
    elif args.command == "area":
        create_area(board, area_name(args.area))
    elif args.command == "join":
        board.join(args.area, args.agent, args.hardware, args.available)
    elif args.command == "checkin":
        board.checkin(args.run, args.state, args.detail or "")
    elif args.command == "leave":
        board.leave(args.run)
    else:
        action = {"watch": watch, "claim": claim, "release": release, "discover": discover, "send": send}
        action[args.command](board, args)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (Refused, Unavailable, OSError, ValueError, subprocess.TimeoutExpired) as failure:
        sys.exit(str(failure))
