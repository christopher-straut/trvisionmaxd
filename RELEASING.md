# Putting out a new version

1. **Write the new version number.** Add an entry at the top of
   `debian/changelog` that says what changed. Put the same number in the
   install lines of `README.md` and in the headers of both manual pages.
   `make test` names a file that was missed.
2. **Send the change to GitHub and wait for the checks.** GitHub builds
   the program, runs the tests, builds and lints the package, installs
   the package on a clean Debian 13, and goes through the release steps
   without releasing anything.
3. **Try the package on a real cooler when the change calls for it.**
   Every run keeps its package for a week, under "Artifacts" on the page
   of the run.
4. **Mark the version.** When the checks have passed on main, push a tag
   named `v` and the version number, such as `v1.2.1`.
5. **Read the waiting release and publish it.** GitHub builds the
   package again from the tag and prepares a release that only the owner
   of the project sees. The notes start as the changelog entry. Rewrite
   the notes for readers where that helps, then press Publish.

A published version stays as it is. A fix is a new version.
