# Publishing freeline to PyPI

Short version: tag a release, GitHub Actions builds wheels for linux + macos +
windows × py 3.10-3.13, uploads them to PyPI. Users then `pip install freeline`
with no compiler.

## One-time setup

### 1. Create a PyPI account

Go to https://pypi.org/account/register/ and create an account. Enable 2FA
(PyPI requires it for uploads).

### 2. Reserve the name

Build + upload a 0.0.0 wheel manually first so no one else grabs the `freeline`
name:

```sh
cd python
pip install build twine
python -m build --wheel --outdir ../dist_bootstrap
twine upload ../dist_bootstrap/*
```

twine will prompt for your PyPI credentials. Done — the name is yours.

Delete the 0.0.0 release from https://pypi.org/manage/project/freeline/ if you
want it cleaner; the name stays reserved.

### 3. Set up trusted publishing (recommended, no secrets)

PyPI's "Trusted Publishers" lets GitHub Actions upload wheels without storing
an API token. Go to:

  https://pypi.org/manage/project/freeline/settings/publishing/

Click "Add a new publisher" and fill in:

- Publisher: GitHub
- Owner: `Tusm11`
- Repository: `freeline`
- Workflow name: `publish.yml`
- Environment name: `pypi`

Then in your GitHub repo settings:

  Settings → Environments → New environment → name it `pypi`

(The `environment: pypi` line in publish.yml references this.)

### 4. Alternative: API token (if trusted publishing feels like too much)

- Go to https://pypi.org/manage/account/token/
- Create a token scoped to the `freeline` project
- Copy it
- In the GitHub repo: Settings → Secrets and variables → Actions → New
  repository secret, name `PYPI_API_TOKEN`, value the token
- Edit `publish.yml`: replace the trusted-publishing block with
  `with: { password: ${{ secrets.PYPI_API_TOKEN }} }` on the publish step

## Every release

```sh
# 1. Bump the version in python/pyproject.toml
# 2. Commit the bump
git commit -am "bump version to v0.1.1"

# 3. Tag and push
git tag v0.1.1
git push origin main --tags
```

The push of the `v0.1.1` tag triggers `publish.yml`. Head to the Actions tab
on GitHub to watch:

1. `wheels on ubuntu-latest` / `macos-latest` / `windows-latest` run in
   parallel (~5 min each). Each produces 4 wheels (py 3.10-3.13).
2. `sdist` runs on linux (~1 min), produces the source tarball.
3. `upload to PyPI` collects everything and pushes to pypi.org.

Within 15 minutes of the tag push, `pip install freeline==0.1.1` works for
anyone on linux x86_64, macOS universal2, or windows amd64.

## Troubleshooting

- **cibuildwheel fails on windows**: usually a path or MSVC issue. Check
  `setup.py`'s Windows branch; the CI runs the same `cl` command you'd run
  locally after `vcvars64.bat`.
- **"File already exists" from PyPI**: version already published, can't
  reupload the same version. Bump and retag.
- **sdist missing C sources**: check `MANIFEST.in`'s `graft ../core` line
  survived. Verify with `python -m build --sdist && tar tf dist/*.tar.gz |
  grep core/`.
