# Security policy

AuraLite OS is a hobby/educational operating system. Its TLS stack
(`lib/libatls`), network code and kernel have **not** been independently
audited; read [`tls.md`](tls.md) §3 and §6.5 before trusting any of it with
something valuable. Reports are still very welcome, and they are handled
privately until a fix is available.

## Reporting a vulnerability

Please **do not** open a public issue, pull request or discussion for a
suspected vulnerability.

Use one of these private channels:

1. **GitHub private vulnerability reporting** (preferred):
   <https://github.com/AlexanderNyr/AuraLite-OS/security/advisories/new>
   (repository → *Security* tab → *Report a vulnerability*).
2. **Email:** nyrovaleksandr80@gmail.com, subject starting with
   `[AuraLite security]`.

Please include, as far as you can:

- the commit hash (or tag) you looked at, and the affected files/functions;
- what an attacker needs (network position, local access, configuration);
- the impact you expect, and a reproduction or proof of concept if you have
  one;
- whether the finding came from manual review, a tool, fuzzing or AI-assisted
  analysis (all are fine; it helps triage);
- how you would like to be credited, or that you prefer not to be.

## What happens next

AuraLite has a single maintainer, so these are targets, not guarantees:

| Step | Target |
|---|---|
| Acknowledgement of your report | within 3 days |
| Triage result (accepted / not a vulnerability / needs more information) | within 14 days |
| Fix or mitigation for an accepted issue | within 90 days, usually much sooner |

For accepted issues the maintainer will:

- keep you informed while the fix is developed, and let you review the fix
  and the advisory text before publication;
- agree a disclosure date with you; fixes are published together with a
  GitHub Security Advisory on that date;
- request a CVE through GitHub for issues that warrant one, and credit you in
  the advisory and in `CHANGELOG.md` unless you ask otherwise.

Please keep the details private until the agreed disclosure date. If 90 days
pass without a fix or a reply, you are free to disclose after giving notice.

## Supported versions

| Version | Supported |
|---|---|
| `main` (latest commit) | ✅ fixes land here |
| `v0.0.2`, `v0.0.1` | ❌ early snapshots; check whether a report also applies, but fixes are not backported |

There are no separately maintained release branches; please verify that a
problem still exists on the current `main` before reporting.

## Scope

In scope: everything in this repository, in particular

- `lib/libatls` (TLS 1.3 client, X.509 and certificate validation,
  cryptographic primitives) and `lib/libahttp`;
- the kernel (system calls, memory management, file systems, drivers, network
  stack) and isolation between user processes;
- the build and CI scripts, where they could compromise a developer machine.

Out of scope:

- findings that only restate the documented limitations in `tls.md` §3 and
  §6.5 (no audit, no side-channel review beyond rule D7, no OCSP/CRL/CT,
  dependence on the OS clock);
- deliberately insecure options when they are used as documented (for
  example, running the TLS client without a trust store);
- bugs in third-party components that are fetched or built alongside
  AuraLite (for example the doomgeneric engine or Rust crates), unless the
  problem is in how AuraLite integrates them; please report those upstream.

## Safe harbour

Good-faith research that respects this policy, avoids harming other people's
data and systems, and gives a reasonable time to fix before disclosure is
welcome. The maintainer will not pursue or support any action against you for
it.
