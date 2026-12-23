"""what every screen of the TUI shares: a reload in a thread worker, run when the screen shows,
on r, and every POLL_S seconds while it is shown if it polls"""

from __future__ import annotations

import contextlib
from collections.abc import Callable
from typing import TYPE_CHECKING, Any, TypeVar, cast

from textual.binding import Binding
from textual.css.query import NoMatches
from textual.screen import Screen

from guildfs.tui.link import ERRORS

if TYPE_CHECKING:
    from guildfs.tui.app import GuildApp

T = TypeVar("T")


class Base(Screen[None]):
    POLL_S = 0.0  # 0: no polling
    BINDINGS = [Binding("r", "reload", "Refresh")]

    @property
    def guild(self) -> GuildApp:
        return cast("GuildApp", self.app)

    def on_mount(self) -> None:
        if self.POLL_S:
            self.set_interval(self.POLL_S, self._poll)

    def on_screen_resume(self) -> None:
        self.reload_drawn()

    def _poll(self) -> None:
        if self.is_current:
            self.reload_drawn()

    def reload_drawn(self) -> None:
        """reloads the screen unless its widgets are not there yet: a tick, a poll or a resume can
        come before they are composed, and the next one finds them"""
        with contextlib.suppress(NoMatches):
            self.action_reload()

    def action_reload(self) -> None:
        """overridden by the screens that show the backend's data"""

    def post(self, fn: Callable[..., Any], *args: Any) -> None:
        """calls `fn` on the UI thread from a worker; nothing once the app has closed"""
        with contextlib.suppress(RuntimeError):
            self.app.call_from_thread(fn, *args)

    def background(self, job: Callable[[], T], then: Callable[[T], None], group: str = "") -> None:
        """runs `job` in a thread worker and `then` with its result on the UI thread, an error going
        to the app; without a group, a newer reload replaces one still running"""

        def run() -> None:
            try:
                result = job()
            except ERRORS as e:
                self.post(self.guild.failed, e)
                return
            self.post(self.guild.found)
            self.post(then, result)

        name = group or type(self).__name__
        self.run_worker(run, thread=True, group=name, exclusive=not group, exit_on_error=False)
