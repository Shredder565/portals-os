"""What a step does, one action at a time. Each action can describe itself as
a shell-like line, so `portals os-install --plan` and the tests see exactly
what would run."""
import dataclasses
import shlex
from typing import Callable, Optional, Sequence

SECRET = "<password>"


@dataclasses.dataclass
class Cmd:
    argv: Sequence[str]
    input: Optional[str] = dataclasses.field(default=None, repr=False)  # fed to stdin
    input_shown: Optional[str] = None   # what to print instead of input (secrets)
    check: bool = True                  # a non-zero exit fails the step
    progress: bool = False              # parse "NN%" from the output for progress
    env: Optional[dict] = None          # extra environment variables

    def render(self):
        line = " ".join(shlex.quote(a) for a in self.argv)
        if self.env:
            line = " ".join(f"{k}={shlex.quote(v)}" for k, v in self.env.items()) + " " + line
        if self.input is not None:
            shown = self.input_shown if self.input_shown is not None else self.input
            line += f"  <<< {shlex.quote(shown)}"
        if not self.check:
            line += "  || true"
        return line


@dataclasses.dataclass
class WriteFile:
    path: str
    content: str
    mode: int = 0o644

    def render(self):
        body = self.content if self.content.endswith("\n") else self.content + "\n"
        return (f"write {self.path} (mode {self.mode:o}):\n"
                + "".join(f"    | {ln}\n" for ln in body.splitlines()).rstrip("\n"))


@dataclasses.dataclass
class Func:
    """A small Python action (decisions that depend on the copied system)."""
    description: str
    fn: Callable[[], Optional[str]] = dataclasses.field(repr=False)

    def render(self):
        return f"# {self.description}"


def chroot(target, *argv, **kw):
    return Cmd(["chroot", target, *argv], **kw)


def render_all(actions):
    return [a.render() for a in actions]
