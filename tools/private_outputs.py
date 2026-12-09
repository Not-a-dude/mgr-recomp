"""Keep generated game-derived material out of the distributable source tree."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PRIVATE_ROOTS = ('analysis', 'docs-private', 'overlay', 'lab', 'third_party')


def require_private_output(path, root=ROOT):
    root = Path(root).resolve()
    # Check lexical and resolved names: a symlink must not bypass the boundary
    # in either direction. External user-selected workspaces are permitted.
    lexical = Path(path).absolute()
    resolved = lexical.resolve()
    for candidate in (lexical, resolved):
        if candidate.is_relative_to(root):
            relative = candidate.relative_to(root)
            if not relative.parts or relative.parts[0] not in PRIVATE_ROOTS:
                raise ValueError(
                    f'Game-derived output must be outside the source tree or under '
                    f'analysis/ or docs-private/: {path}')
    return resolved
