# Resume-token (simulation)

Companion to protocol `docs/architecture/resume-token.md`.

## Rule

When simulation applies a queued `proto_action` and emits a RESULT,
copy `resume_token` and `token_len` from the slot onto the RESULT
unchanged.

Do not interpret the token. Do not reject on its contents.
Empty is already rejected by communication before the slot is queued.

## Done

- Every RESULT for an applied action carries the same token bytes that
  arrived in the command.
