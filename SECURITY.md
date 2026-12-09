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

## Publisher identity (Ed25519) and build key

Settings > Build authenticity shows source/build details and verification
status, with a **View build key on GitHub** button linking to the original
repository's workflow run. New builds publish the public SHA-256 fingerprint
of AZBuildIdentity.json and the unsigned IPA checksum in that run's Summary.
Older runs may show the fingerprint only in their build logs. The app no
longer displays or copies the fingerprint in its UI. The internal AZBuildKey
manifest digest remains in Info.plist for offline verification; it is public
metadata, not an activation secret, and can still be extracted from an IPA.
The raw 64-byte AZBuildIdentity.sig is checked offline using Apple's
CryptoKit against the 32-byte public key pinned in AZPublisherKey.h.
The signature covers the exact manifest bytes, including repository,
branch, commit, run, version and build number. The key fingerprint is
not a signature. The app is silent only for a matching canonical
manifest with a valid pinned-key signature. Other builds receive a
dismissible warning with Continue anyway and the official repo link.
Acknowledgment is local and keyed to identifiable build metadata.

This is NOT a signature of the executable or all resources: a copied
signed manifest can be replayed and a malicious fork can remove checks.
Apple re-signing does not change the manifest signature if its bytes
are preserved. External Sigstore verification of the original unsigned
IPA is the independent full-file trust check. Signed experimental CI
artifacts are not necessarily published official releases.

### Maintainer provisioning (required once)

Use Python 3.10+ and OpenSSL 3 on a trusted local machine. From a checkout:

```sh
python3 tools/release-identity.py keygen /absolute/private/path/azaharfe-publisher.pem
```

Use a new path outside the repository and keep the private PEM secret,
with an encrypted backup. The command prints only the public raw key
as 64 lowercase hex characters. Set AZ_PUBLISHER_PUBLIC_KEY_HEX in
ios-app/AzaharIOS/AZPublisherKey.h to that value and commit only the
public key. In GitHub Settings > Secrets and variables > Actions,
create repository secret AZAHARFE_ED25519_PRIVATE_KEY with the complete
private PEM (including BEGIN/END lines). Never paste it in chat, logs,
source or issue text. Review and restrict workflow write access: a
malicious workflow with access to the secret could steal it. Prefer
protected branches and appropriately controlled signing environments.
Set both values before the next canonical build. No real key is
committed by the implementation; before provisioning, builds remain
usable but unverified and official publication fails its signature gate.

Canonical workflow signing verifies the derived public key matches
the pin before signing; mismatched or partially configured keys fail
CI rather than quietly sign. Forks and other branches do not receive
the canonical signing step. No private PEM is packaged. If rotating,
generate a new private key, update the secret and public pin together,
and retain authenticated old public keys for historical verification.
Existing installed builds keep their old pin until upgraded. A lost
or exposed key requires rotation and incident notification; no online
revocation or automatic key rotation is implemented.

No account registration, device binding, kill switch, telemetry or
activation gate is used. Independent builds remain usable under GPL.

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
