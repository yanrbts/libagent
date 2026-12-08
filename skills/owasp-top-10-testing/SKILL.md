---
name: owasp-top-10-testing
description: Test an application against the OWASP Top 10. Covers systematic assessment of each category in the current OWASP Top 10:2025 (broken access control including SSRF, security misconfiguration, software supply chain failures, cryptographic failures, injection, insecure design, authentication failures, integrity failures, logging and alerting failures, mishandling of exceptional conditions). Reports only what can be actually proven, mapped back to the category with evidence. Also covers the OWASP API Security Top 10 (2023). Use when the user asks for an OWASP Top 10 assessment, OWASP compliance testing, or a security review mapped to OWASP categories.
license: Apache-2.0
---

# Test against the OWASP Top 10

The OWASP Top 10 is a taxonomy of risk categories, not a test suite. "OWASP Top 10 testing" means exercising each category against the real application and reporting what is actually exploitable.

**Use the current edition: [OWASP Top 10:2025](https://owasp.org/Top10/)** (8th installment, superseding 2021). Ask the user before targeting an older edition — some compliance checklists still reference 2021, and a report labelled with the wrong edition is misleading.

Key differences from 2021:
- **SSRF is folded into A01**
- **A03 Software Supply Chain Failures** expands the old "Vulnerable and Outdated Components"
- **A10 Mishandling of Exceptional Conditions** is new
- A02 Security Misconfiguration moved from position 5 to 2

## What is and is not testable

Be straight with the user about coverage limits. Claiming a clean sweep of all ten categories is misleading.

| Category (2025) | Coverage |
|---|---|
| A01 Broken Access Control (incl. SSRF) | **Strong** — cross-user/tenant access, privilege escalation, IDOR, and SSRF (including blind, via out-of-band callbacks) can be exploit-validated. Needs two accounts plus a privileged one to properly prove the authorization half. |
| A02 Security Misconfiguration | **Strong** — debug endpoints, verbose errors, permissive CORS, missing hardening, default credentials, exposed admin surfaces. |
| A03 Software Supply Chain Failures | **Partial** — version fingerprinting and vulnerable/outdated dependency review when source is supplied. Build-system and distribution-infrastructure compromise (the broader half of this category) is out of scope for a pure runtime scan — pair with SCA and build-provenance controls. |
| A04 Cryptographic Failures | **Partial** — transport configuration, unencrypted data in transit, secrets and tokens leaked in responses. At-rest cryptography and key management usually require source or infrastructure review. |
| A05 Injection | **Strong** — SQL/NoSQL/command/template injection and XSS, exploit-validated. |
| A06 Insecure Design | **Partial** — business-logic abuse (price/quantity tampering, workflow skipping, race conditions) can be found where reachable; design intent still needs human review and threat modelling. |
| A07 Authentication Failures | **Strong** — authentication bypass, weak session/token handling, password-reset and MFA flaws. |
| A08 Software or Data Integrity Failures | **Partial** — insecure deserialization and unsigned-update paths where reachable; CI/CD trust boundaries are not runtime-testable. |
| A09 Security Logging & Alerting Failures | **Not testable from outside** — requires reviewing the logging and alerting pipeline. State this clearly rather than reporting it as passed. |
| A10 Mishandling of Exceptional Conditions | **Partial** — actively probe error handling and fail-open behavior (malformed input, forced errors, race and timeout conditions) and report what leaks or bypasses a control; exhaustive coverage of internal error paths needs source review. |

For APIs, run the same exercise against the **OWASP API Security Top 10 (2023)**:
- API1 Broken Object Level Authorization (BOLA)
- API3 Broken Object Property Level Authorization (excessive data exposure + mass assignment)
- API5 Broken Function Level Authorization
- and the remaining categories

## How to run the assessment

Maximum category coverage comes from having both the source code and a running instance, plus credentials at two privilege levels (and preferably a privileged/admin account).

Recommended approach:

1. **Preparation**
   - Obtain at least two distinct user accounts belonging to different tenants/organizations.
   - Obtain one privileged (admin) account if possible.
   - Confirm the target environment (staging is preferred over production).
   - Clarify scope exclusions (e.g. billing endpoints, outbound email, third-party integrations).

2. **Execution**
   - Systematically walk through every 2025 category.
   - Prioritise A01 (cross-org access, privilege escalation, SSRF), A02, A05, A07, and A10.
   - For each category, attempt real exploitation rather than just checking for presence of a control.
   - Record proof-of-concept steps for every finding.

3. **Depth**
   - A quick scan is not sufficient for a proper Top 10 assessment. Prefer a deeper, more thorough pass that deliberately covers the harder categories.

## Report honestly

Group findings by OWASP category and, for each category, state:

- What was attempted
- What was proven (with PoC)
- What could not be assessed (A09 is always in this bucket; A03/A04/A06/A08/A10 are partially testable)

Always label the report with the exact edition used (OWASP Top 10:2025).

Verify every proof-of-concept before including it. A clean report only means nothing exploitable was proven **in the scope and depth that was analyzed**.

## After the assessment

1. Remediate the confirmed findings.
2. Re-test the specific issues to prove they are closed.
3. For ongoing coverage as the application evolves, integrate relevant checks into CI/CD pipelines and regular regression testing.