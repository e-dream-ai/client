---
name: downloads
description: Report download counts for recent GitHub releases of the client, split by platform. Use when the user asks how many downloads, installs, or how much adoption recent releases have.
argument-hint: "[number of releases, default 5]"
---

Report GitHub release download counts for this repo.

N is `$ARGUMENTS` if a number was given, otherwise 5.

1. Fetch the releases (newest first):

   ```bash
   gh api "repos/{owner}/{repo}/releases?per_page=50" --jq '.[] | "\(.tag_name)\t\(.published_at[:10])\t\(if .prerelease then "pre" else "rel" end)\t\([.assets[] | "\(.name)=\(.download_count)"] | join(", "))"'
   ```

   Raise `per_page` (max 100) if N is over 50.

2. Classify each asset by platform:
   - **Windows:** `.exe`, or any name containing `windows` (older Windows builds were `.zip`)
   - **Linux:** `.AppImage`
   - **Mac:** `.dmg`, and any other `.zip` (Mac shipped as `.zip` before 0.17)

3. Show one table of the last N releases, prereleases and full releases together, newest first, with these 7 columns: release, published date, type (release or prerelease), Mac, Windows, Linux, total. Write "none shipped" where a platform has no asset, not 0. End with a totals row that sums each platform column and the total column.

4. Lead with the grand total in one sentence, before the table.

These are GitHub asset download counts: they count every fetch of the file from the release, whoever made it, and nothing downloaded from elsewhere.
