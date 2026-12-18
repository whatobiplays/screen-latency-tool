# Gradle cache reuse verification

This file does not change build or release configuration. A pull request for it still runs the repository’s normal validation workflow.

Expected source entry:

- Cache ID: `12332100381`
- Key: `gradle-dependencies-v2-0013cb1204e443e427973a4769c80481`
- Scope: `refs/heads/main`

The ordinary pull-request run must show this entry restored from the main scope. A cache entry saved by the pull request does not prove main-to-PR reuse.
