# Contributing

All contributions are welcome, including those created or assisted by artificial intelligence (AI).

**The use of AI is explicitly permitted**, without any requirement to disclose its use.

All changes must be appropriately tested and verified before submission, regardless of whether they were produced manually or with AI assistance.

Contributors are responsible for ensuring that their changes work as intended and do not introduce regressions.

## Reporting security vulnerabilities

Do not report suspected security vulnerabilities in public issues or pull
requests. Use GitHub Private Vulnerability Reporting:

<https://github.com/daviduhden/emuxfs/security/advisories/new>

See [`SECURITY.md`](SECURITY.md) for scope, supported versions, the
information to include, and the coordinated disclosure process. Ordinary bugs
and usability reports remain welcome through public issues.

## Secrets and local configuration

Do not commit credentials, tokens, private keys, or production paths. Local
legacy-suite paths belong in the untracked `test.conf`. If future automation
needs credentials, use GitHub Actions Secrets and protected environments
rather than workflow literals. If a credential is committed accidentally,
revoke and replace it immediately and follow [`SECURITY.md`](SECURITY.md).
