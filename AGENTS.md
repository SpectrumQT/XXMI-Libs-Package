## Commit messages

Use Conventional Commits for all commit messages. Write the subject as
`<type>: <description>` or `<type>(<scope>): <description>` when a scope helps
identify the affected component. Use `feat` for new features and `fix` for bug
fixes.

Add `!` before the colon or include a `BREAKING CHANGE:` footer only when a
change breaks compatibility with the latest published stable release.
If only development builds are affected, describe any required migration in
the commit body without a breaking change marker. This includes changes to
unreleased APIs, configuration formats, caches, captures and generated data.

Example: `docs: clarify shader build instructions`
