# Dockbase continuous integration

Dockbase's current GitHub Actions checks are intentionally limited to the
Linux backend it implements:

| Workflow | Trigger | Verification |
| --- | --- | --- |
| `ci.yml` | Pull requests and pushes to `main` | Configures, builds, and runs the complete CTest suite, including the HTTP process/restart workflow. |
| `sanitizers.yml` | Pull requests and pushes to `main` | Rebuilds and runs the same suite with AddressSanitizer and UndefinedBehaviorSanitizer. |

Actions are pinned to a commit SHA and workflows use read-only repository
permissions. No successful GitHub Actions run is claimed for this renamed
project yet. Windows, RTOS, fuzzing, benchmarks, and release-artifact jobs
are outside this Linux backend's current CI scope; Dockbase's local
test suite is the current verification source.

Repository branch-protection settings are hosted outside the source tree. If
the repository is renamed on GitHub, verify its required-check names against
these new workflows.
