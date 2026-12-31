# SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

from collections import Counter, defaultdict
from datetime import datetime, timezone
from html import escape
from pathlib import Path
import tempfile
import time
import webbrowser

INTERVAL = 30
FETCH_LEAD = 3


def label(value, fallback=""):
    return escape(value.strip()) if isinstance(value, str) and value.strip() else fallback


def count(n, name):
    return f"{n} {name}" if n == 1 else f"{n} {name}s"


def age(seen, now):
    minutes = int((now - datetime.fromisoformat(seen.replace("Z", "+00:00"))).total_seconds() / 60)
    if minutes >= 1440:
        return f"{minutes // 1440} d ago"
    if minutes >= 60:
        return f"{minutes // 60} h ago"
    return "just now" if minutes < 1 else f"{minutes} min ago"


def issue_link(tracker, issue, anchor=""):
    number = int(issue["number"])
    return (f'<a href="https://github.com/{tracker}/issues/{number}{anchor}" target="_blank" '
            f'rel="noopener noreferrer">#{number} {label(issue["title"])} &#8599;</a>')


def field_list(details):
    fields = "".join(f"<dt>{key}</dt><dd>{value}</dd>" for key, raw in details if (value := label(raw)))
    return f"<dl>{fields}</dl>" if fields else ""


def session_row(info, tasks, area_key, now, overdue):
    task_id = info.get("task")
    task = tasks.get(task_id) if type(task_id) is int else None
    assigned = task and task["area"] == info["area"] and info["owner"] in task["owners"]
    if assigned:
        focus = f'#{task_id} {label(task["title"])}'
        caption = label(task["status"], "Assigned")
    else:
        focus = label(info.get("available"), "Available")
        caption = "Check claim" if task_id else "Focus"
    checked = info["checked_in"]
    health = "No check-in"
    if checked:
        health = f'<time datetime="{label(checked)}">Checked in {age(checked, now)}</time>'
    state = label(info["state"], "Unreported")
    activity = label(info.get("detail"))
    details = [("Check-in", checked), ("Due", info["due"]), ("Presence", info["seen"]),
               ("Branch", info.get("branch")), ("Scope", info.get("scope")),
               ("Hardware", info.get("hardware")), ("OS", info.get("system")),
               ("Run", info["run"])]
    return f"""<details class="run {area_key}">
      <summary>
        <span class="meta"><b>{label(info["area"])}</b>{label(info["agent"])}
          <span class="badge {state}">{state.capitalize()}</span>
          <span class="health">{'Overdue &middot; ' if overdue else ''}{health}</span></span>
        <span class="work"><small>{caption}</small>{focus}</span>
        {f'<span class="activity">{activity}</span>' if activity else ''}
      </summary>
      {field_list(details)}
    </details>"""


def roster(sessions, tasks, keys, now, overdue=False):
    people = defaultdict(list)
    for info in sessions:
        people[info["owner"]].append(info)
    cards = []
    for index, (owner, runs) in enumerate(sorted(people.items(), key=lambda pair: pair[0].casefold())):
        rows = "".join(session_row(r, tasks, keys[r["area"]], now, overdue)
                       for r in sorted(runs, key=lambda r: (r["area"], r["joined"])))
        initials = label(owner[:2].upper())
        cards.append(f"""<article style="--order:{index}">
          <header><span class="avatar" aria-hidden="true">{initials}</span>
          <strong>{label(owner)}</strong></header><div>{rows}</div></article>""")
    return "".join(cards)


def task_row(issue, area_key, tracker):
    owners = ", ".join(label(owner) for owner in issue["owners"]) or "Unassigned"
    blocked = f' &middot; {count(issue["blocked"], "blocker")}' if issue["blocked"] else ""
    return f"""<li class="{area_key}">
      <div class="meta"><b>{label(issue["area"], "Other")}</b>{label(issue["priority"])}
        <span>{label(issue["status"], "No status")}{blocked}</span></div>
      <div>{issue_link(tracker, issue)}</div><span class="owners">{owners}</span>
    </li>"""


def message_row(message, sessions, area_key, tracker):
    fields = message["fields"]
    author = message["author"]
    kind = message["kind"]
    sender = label(author)
    run = fields.get("run")
    source = sessions.get(run) if isinstance(run, str) else None
    if source and source["owner"] == author and source["area"] == message["area"]:
        sender += f'<small>{label(source["agent"])}</small>'
    target = fields.get("to")
    recipient = label(target, "Everyone")
    destination = sessions.get(target) if isinstance(target, str) else None
    if destination and destination["area"] == message["area"]:
        recipient = f'{label(destination["owner"])}<small>{label(destination["agent"])}</small>'
    text = next((fields[k] for k in ("detail", "scope", "remaining", "reason")
                 if isinstance(fields.get(k), str) and fields[k].strip()), message["body"])
    preview = escape(" ".join(text.split())[:160])
    details = [("From run", run), ("To", target), ("Branch", fields.get("branch")),
               ("Commit", fields.get("commit")), ("Status", fields.get("status"))]
    created = message["created"]
    date = datetime.fromisoformat(created.replace("Z", "+00:00"))
    link = issue_link(tracker, message, f'#issuecomment-{int(message["id"])}')
    return f"""<details class="message {area_key}">
      <summary><span class="columns" role="row">
        <time role="cell" datetime="{label(created)}" title="{label(created)}">{date:%H:%M}
          <small>{date:%d %b}</small></time>
        <span role="cell"><span class="badge {kind.lower().replace(" ", "-")}">{kind}</span></span>
        <span role="cell">{sender}</span><span role="cell">{recipient}</span>
        <span role="cell">{label(message["area"], "Other")}<small>#{int(message["number"])}</small></span>
        <span role="cell" class="preview">{preview}</span>
      </span></summary>
      <div class="body"><div>{link}<time datetime="{label(created)}">{date:%Y-%m-%d %H:%M:%S} UTC</time></div>
        <p dir="auto">{escape(text)}</p>{field_list(details)}</div>
    </details>"""


def stats(key, developers, runs, overdue, tasks, mode):
    switch = ""
    target = "all" if key == "overall" else key
    if mode == "live":
        switch = f'<a href="paused.html#{target}">Pause refresh</a>'
    elif mode == "paused":
        switch = f'<a href="dashboard.html#{target}">Resume live</a>'
    return f"""<div class="stats {key}"><strong class="{'active' if developers else 'quiet'}">
      {count(developers, "developer")} online</strong>
      <span>{count(runs, "session")}</span>
      {f'<span class="warning">{overdue} overdue</span>' if overdue else ''}
      <span>{count(tasks, "open task")}</span>{switch}</div>"""


def render(data, project, tracker, mode="snapshot"):
    now = datetime.fromtimestamp(time.time(), timezone.utc)
    online = data["online"]
    sessions = Counter(s["area"] for s in online)
    overdue = Counter(s["area"] for s in data["overdue"])
    by_run = {s["run"]: s for s in online + data["overdue"]}
    tasks = {i["number"]: i for i in data["issues"] if i["status"] != "Area"}
    areas = set(sessions) | set(overdue) | {i["area"] for i in data["issues"] + data["messages"]}
    keys = {area: "a" + (area or "").encode().hex() for area in sorted(areas, key=lambda a: a or "")}
    totals = [stats("overall", len({s["owner"] for s in online}), len(online),
                    len(data["overdue"]), len(tasks), mode)]
    filters = ['<a id="all" href="#all">All areas</a>']
    styles = []
    for area, key in keys.items():
        developers = {s["owner"] for s in online if s["area"] == area}
        totals.append(stats(key, len(developers), sessions[area], overdue[area],
                            sum(task["area"] == area for task in tasks.values()), mode))
        filters.append(f'<a id="{key}" href="#{key}">{label(area, "Other")} '
                       f'<b title="Active sessions">{sessions[area]}</b></a>')
        styles.append(f"""body:has(#{key}:target) .stats.{key} {{ display:flex }}
            body:has(#{key}:target) :is(.run,li,.message):not(.{key}),
            body:has(#{key}:target) :is(article,.late,.log):not(:has(.{key})),
            body:has(#{key}:target) section:has(.{key}) .empty {{ display:none }}""")
    active = roster(online, tasks, keys, now)
    late = roster(data["overdue"], tasks, keys, now, overdue=True)
    queue = "".join(task_row(task, keys[task["area"]], tracker) for task in tasks.values())
    messages = "".join(message_row(m, by_run, keys[m["area"]], tracker) for m in data["messages"])
    columns = "".join(f'<span role="columnheader">{name}</span>'
                      for name in ("UTC", "Type", "Sender", "Recipient", "Issue", "Message"))
    css = Path(__file__).with_suffix(".css").read_text(encoding="utf-8")
    refresh = f'<meta http-equiv="refresh" content="{INTERVAL}">' if mode == "live" else ""
    heading = "" if mode == "snapshot" else "<h1>Developer swarm</h1>"
    caption = f"Refreshes every {INTERVAL}s" if mode == "live" else mode.capitalize()
    return f"""<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="referrer" content="no-referrer">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'">
{refresh}<title>Eglantine &middot; Developer swarm</title>
<style>{css}{"".join(styles)}</style></head>
<body class="{'snapshot' if mode == 'snapshot' else 'live'}"><main>
{heading}{"".join(totals)}
<nav aria-label="Filter by area">{"".join(filters)}</nav>
<section aria-label="Online developers">{active}
<p class="empty">No active sessions in this view.</p></section>
<details class="late"><summary>Overdue check-ins</summary>{late}</details>
<section><h2>Open tasks</h2><ul>{queue}</ul>
<p class="empty">No open tasks in this view.</p></section>
<section><h2>Messages <small>Newest first &middot; Select a row to read</small></h2>
<div class="log" role="table" aria-label="Messages">
<div class="columns" role="row">{columns}</div>{messages}</div>
<p class="empty">No messages in this view.</p></section>
<footer><span>{caption} &middot; {now:%H:%M:%S} UTC</span>
<a href="https://github.com/orgs/{tracker.split('/')[0]}/projects/{int(project)}"
target="_blank" rel="noopener noreferrer">Private GitHub Project &#8599;</a></footer>
</main></body></html>"""


def show(data, project, tracker, refresh):
    if refresh is None:
        print(render(data, project, tracker))
        return
    with tempfile.TemporaryDirectory(prefix="eglantine-swarm-") as directory:
        page = Path(directory) / "dashboard.html"
        next_page = page.with_suffix(".tmp")
        try:
            first = True
            while True:
                for mode, filename in (("paused", "paused.html"), ("live", page.name)):
                    next_page.write_text(render(data, project, tracker, mode), encoding="utf-8")
                    next_page.replace(page.with_name(filename))
                if first:
                    print(f"Private dashboard at {page}. Press Ctrl+C to close.", flush=True)
                    webbrowser.open(page.as_uri())
                    first = False
                time.sleep(INTERVAL - FETCH_LEAD)
                data = refresh()
        except KeyboardInterrupt:
            return
