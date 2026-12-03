# minisign test fixtures (TEST KEYS ONLY)

Produced once with the stock `minisign` 0.12 tool; the secret keys were
deleted right after signing.  These public keys are **test fixtures**:
never install them as a trusted gtopt policy key.

| File | What |
|---|---|
| `test.pub` | test public key A |
| `other.pub` | test public key B (never signed anything here) |
| `policy.json` | a policy document (format `gtopt-policy`, version 1) |
| `policy.json.minisig` | `minisign -S` (pre-hashed `ED`) by key A |
| `policy.json.legacy.minisig` | `minisign -S -l` (legacy `Ed`) by key A |

Regenerate (new keys, new signatures):

```bash
d=$(mktemp -d)
minisign -G -W -p test.pub -s "$d/test.key"
minisign -G -W -p other.pub -s "$d/other.key"
minisign -S -s "$d/test.key" -m policy.json -t "gtopt test fixture"
minisign -S -l -s "$d/test.key" -m policy.json \
  -x policy.json.legacy.minisig -t "gtopt test fixture (legacy)"
rm -rf "$d"
```
