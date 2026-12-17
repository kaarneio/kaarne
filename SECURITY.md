# Security policy

## Supported versions

kaarne is pre-release software. Security fixes go into the current development line; there are no long-term
support branches yet.

## Reporting a vulnerability

Please do not report a vulnerability in a public issue, pull request or discussion.

Use GitHub's private vulnerability reporting for the repository
[kaarneio/kaarne](https://github.com/kaarneio/kaarne): open the repository's **Security** tab and choose
**Report a vulnerability**. The report is visible only to you and the maintainers.

Please include:

- what you found and the version or commit it affects;
- the steps to reproduce it, or a proof of concept;
- what an attacker could do with it.

You will get an acknowledgement as soon as a maintainer reads the report. We will keep you informed while we
investigate and fix the problem, and we will agree with you on when it is made public.

## Scope

A vulnerability in kaarne's own code or in what it ships: the daemon and its HTTP and MCP interfaces,
authentication and tokens, the storage layer, the installers and the web dashboard. Problems in a third-party
component are best reported to that component's own project; tell us as well if kaarne is affected.

## Privacy and data retention

kaarne stores full agent session transcripts in its database. Instance administrators can read every transcript; any other signed-in member can read
the transcripts of sessions in the workspaces they belong to. If you run kaarne for a team, you are responsible for complying with the privacy and data-retention laws that apply to you.
Agree with everyone on the instance that transcripts are retained and visible to administrators and to the members of the session's workspace before they use it.