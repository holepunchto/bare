# Releasing

A Bare release ships three npm packages from three repositories. Release them in this order.

| Package        | Repository                 | What it is                                                                  |
| -------------- | -------------------------- | --------------------------------------------------------------------------- |
| `bare`         | `holepunchto/bare`         | The JavaScript launcher. No binary inside.                                  |
| `bare-runtime` | `holepunchto/bare-runtime` | The binaries, one `bare-runtime-<platform>-<arch>` package per target (13). |
| `bare-headers` | `holepunchto/bare-headers` | The C headers for building addons.                                          |

`bare` depends on `bare-runtime`, so users only get new native code once `bare-runtime` is released.

## 1. `bare`

Start from an up to date `main` that already has what you want to ship.

```sh
git checkout main && git pull
git checkout -b release/X.Y.Z
npm version <patch|minor|major> -w npm
```

`npm version` writes `npm/package.json` and `package-lock.json`. In a workspace it makes no commit and no tag, so finish by hand:

1. Set `VERSION X.Y.Z` in the `project()` line of `CMakeLists.txt`.
2. Commit the three files as `X.Y.Z`.
3. Tag and push:

```sh
git tag -a vX.Y.Z -m "X.Y.Z"
git push -u origin release/X.Y.Z
git push --tags
```

The tag starts the `Publish` workflow, which publishes `bare` to npm. Open a PR titled `X.Y.Z` and ask for the approval.

## 2. `bare-runtime`

Needs the `vX.Y.Z` tag of `bare`, not the npm package. Branch `release/X.Y.Z`, three commits:

1. `Update Bare`: in `CMakeLists.txt`, `fetch_package("github:holepunchto/bare@X.Y.Z")`.
2. `Update packages`: the version of the 13 packages in `npm/`.

```sh
npm version X.Y.Z -ws --no-git-tag-version --no-workspaces-update
```

3. `X.Y.Z`: the root `package.json` version and its 13 `optionalDependencies`.

```sh
for p in $(ls npm); do npm pkg set "optionalDependencies.bare-runtime-$p=X.Y.Z"; done
npm version X.Y.Z --no-git-tag-version --force
```

Only the last commit gets the tag:

```sh
git tag -a vX.Y.Z -m "X.Y.Z"
git push -u origin release/X.Y.Z
git push --tags
```

The tag starts `Publish`: it builds the 13 targets, then publishes `bare-runtime` and the 13 platform packages. Open a PR titled `X.Y.Z` and ask for the approval.

## 3. `bare-headers`

Only when a public header changed. One commit `X.Y.Z`:

- `CMakeLists.txt`: `fetch_package("github:holepunchto/bare@X.Y.Z")`
- `package.json`: the version

Tag `vX.Y.Z`, push the branch and the tag, open a PR titled `X.Y.Z` and ask for the approval.

## Things to know

- Every `Publish` run waits for an approval in the `npm` environment. The approver cannot be the person who pushed the tag.
- `Publish` does not wait for `Integrate`. A red test on `main` does not stop a release.
- In `bare-runtime`, one failed build cancels the 12 others. If the failure is a network error, rerun the failed jobs: no new commit or tag is needed.
- `npm install` in `bare-runtime` needs `--force`, because the platform packages do not match your machine.
