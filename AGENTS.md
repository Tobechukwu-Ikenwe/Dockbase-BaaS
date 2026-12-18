# Dockbase engineering agreement

1. Inspect Dockbase source and current Git status before changes; preserve existing work.
2. Keep the HTTP service, authentication, authorization, SQLite persistence, and file storage in clear modules.
3. Add regression coverage for correctness and security bugs; run the relevant Dockbase test suite before reporting completion.
4. Do not claim production readiness, durability, or performance without matching test or benchmark evidence.
5. Keep Dockbase independent from GenSQL. Do not add a second SQL engine or expose arbitrary SQL to HTTP clients.
6. Use RAII, prepared SQL statements, explicit input validation, narrow interfaces, and strict warnings.
7. Keep configuration and token prefixes Dockbase-branded. Never commit local secrets or user data.
8. Document current limitations in `docs/limitations.md` and update `STATUS.md` at the end of each work session.
9. Prefer small conventional commits when committing; never stage unrelated user changes.
