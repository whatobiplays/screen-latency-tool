# Gradle cache reuse verification

This note accompanies a temporary pull request that checks whether a normal same-repository PR restores the Gradle dependency cache published by `main`. It has no build or release effect.

Expected source entry:

- Cache ID: `12332100381`
- Key: `gradle-dependencies-v2-0013cb1204e443e427973a4769c80481`
- Scope: `refs/heads/main`

The ordinary pull-request run must show this entry restored from the main scope. A cache entry saved by the pull request does not prove main-to-PR reuse.
