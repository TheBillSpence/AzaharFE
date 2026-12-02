# AzaharFE release authenticity and security

## Verify before sideloading

Download the original unsigned IPA from the project's GitHub Releases or
the SUPER-EXPERIMENTAL DISPLAY IPA workflow artifacts. Each successful
provenance job creates a GitHub/Sigstore signed attestation for the exact
unsigned IPA bytes. The checksum is also available as a separate artifact.
A successful compilation alone does not mean the provenance job succeeded
or that the build is an official release.

Use an up-to-date GitHub CLI and authenticate if requested:

```sh
gh attestation verify AzaharFE.ipa \
  --repo TheBillSpence/AzaharFE \
  --signer-workflow TheBillSpence/AzaharFE/.github/workflows/super-experimental-display.yml \
  --source-ref refs/heads/SUPER-EXPERIMENTAL-DISPLAY \
  --deny-self-hosted-runners
```

For experimental artifacts substitute the actual IPA filename. To bind the
check to an expected commit, append `--source-digest FULL_COMMIT_SHA`.
The signature verifies source/workflow origin and exact file bytes; it does
not guarantee software quality, safety, absence of bugs or official release
status. Check Releases for that distinction. Do not trust an independently
modified IPA merely because its UI displays the expected project name.

SideStore, AltStore and other signers change IPA bytes. Verify the untouched
download first. GitHub signing attests provenance; it does NOT provide an
Apple code-signing identity or install permission.

## Build key

Settings > Build authenticity shows a per-build public SHA-256 fingerprint
of AZBuildIdentity.json, plus source/build details and a link to the workflow
run. A missing or mismatched identity is reported, but the emulator remains
usable. This metadata check is not a signature check: anyone with the source
can alter both the manifest and its hash. The external signed attestation is
the trust anchor. No embedded secret, account registration, device binding,
remote kill switch, telemetry or activation gate is used. The GPL allows
independent builds; they must not falsely impersonate this project.

The home screen shows a non-blocking authenticity notice for unstamped,
mismatched or noncanonical repository/branch metadata only. Matching
canonical metadata stays silent, including experimental CI builds. The
notice offers Continue anyway and the fixed official GitHub repository
link. Acknowledgment is local and keyed to identifiable build metadata;
it may persist for unstamped builds sharing the same version/build number.
This is not an offline publisher signature or full IPA integrity check.
Verify the original unsigned IPA externally as described above.

## Repository protection (maintainer setup)

The two JSON files under .github/rulesets are templates, not active policies.
With repository administrator access open Settings > Rules > Rulesets and
import each JSON using New ruleset > Import a ruleset (or create equivalent
rules manually). Review the target refs and activate.

- Protected branches: master and SUPER-EXPERIMENTAL-DISPLAY; prevent
  non-fast-forward updates and deletion. Normal fast-forward development
  pushes remain allowed.
- Protected release tags: v*; prevent moving or deleting existing tags,
  while permitting new release tags.

Keep repository write/admin access limited to trusted maintainers, protect
the owner account with 2FA/passkeys, and review workflow changes carefully.
Optionally enable immutable releases in Settings if available. Use required
review/check rules only after deciding on a PR-based release process; do not
require the currently failing unrelated checks without repairing them first.
These rules do not prohibit local forks or changes to other repositories.

If you find impersonation or a licensing violation, preserve evidence and
contact the relevant copyright holder. Report security issues privately via
GitHub's private vulnerability reporting if enabled, or contact the maintainer
without publishing exploit details or personal information.

## Source and license

Original contributions retain their copyrights; upstream licenses and notices
remain unchanged. See AZAHARFE-NOTICE.md and LICENSE.txt. No trademark
registration is claimed. This is release authenticity, not DRM.
