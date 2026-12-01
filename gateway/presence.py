"""Short-lived, anonymous observations for deciding when the companion can speak."""

from dataclasses import dataclass, field
import re


FRAME_GAP_SECONDS = 16
WELCOME_WINDOW_SECONDS = 20
WELCOME_COOLDOWN_SECONDS = 20
LULL_SECONDS = 15
FOLLOWUP_SECONDS = 25


def closes_conversation(text):
    words = re.sub(r"^(?:你好[，, ]*)?破冰小子[，,、：:！! ]*", "", text.strip())
    words = re.sub(r"[，。！？、,.!?\s]", "", words)
    return re.fullmatch(
        r"(?:谢谢(?:你)?|好(?:的)?|那)?(?:我们|我|咱们)?(?:先聊到这(?:里|儿)?[吧啦了]?|"
        r"今天(?:就)?(?:聊)?到这(?:里|儿)?[吧啦了]?|(?:今天)?(?:先)?不聊了|不用了|"
        r"先这样(?:吧)?|下次再聊|回头再聊|再见|拜拜|不了)(?:谢谢(?:你)?|拜拜)?", words
    ) is not None


def is_followup_text(text):
    words = re.sub(r"[，。！？、,.!?\s]", "", text)
    if words in {"谢谢", "谢谢你", "破冰小子谢谢", "破冰小子谢谢你", "你好破冰小子谢谢", "你好破冰小子谢谢你"}:
        return False
    return (2 <= len(words) <= 160 and not closes_conversation(text) and
            not re.fullmatch(r"(?:嗯|哦|噢|啊|呃|唔|哈|好|好的|好吧|行|对|是的|是啊|是呀|谢谢)+", words))


def occupancy(count):
    if count is None:
        return "unknown"
    return ("empty", "solo", "pair")[count] if count < 3 else "group"


@dataclass
class Presence:
    stable: int | None = None
    candidate: int | None = None
    sampled_at: float | None = None
    welcome_at: float | None = None
    quiet_after: float = 0.0
    last_spoken: float | None = None
    last_conversation: float | None = None
    muted: bool = False
    natural_paused: bool = False
    last_lull_topic: str = ""
    followup_until: float = 0.0
    audience_revision: int = 0
    seen_participants: bool = False

    def solo(self, now):
        return (self.stable == self.candidate == 1 and self.sampled_at is not None and
                now - self.sampled_at <= FRAME_GAP_SECONDS)

    def observe(self, count, now):
        """Require two consecutive readings; camera downtime starts a new baseline."""
        if self.sampled_at is not None and now - self.sampled_at > FRAME_GAP_SECONDS:
            self.stable = self.candidate = self.welcome_at = None
            self.last_conversation = None
        if self.candidate != count:
            self.followup_until = 0.0
            self.audience_revision += 1
        self.sampled_at = now
        if count == self.stable:
            self.candidate = count
            return "steady"
        if count != self.candidate:
            self.candidate = count
            return "pending"
        previous, self.stable = self.stable, count
        if count > 0:
            self.seen_participants = True
        self.welcome_at = None
        if previous is None:
            return "baseline"
        if count > previous:
            self.welcome_at = now
            return "joined"
        self.last_conversation = None
        return "left"

    def automatic_line(self, scene, now):
        if (self.muted or not self.stable or self.candidate != self.stable or
                self.sampled_at is None or now - self.sampled_at > FRAME_GAP_SECONDS or
                now < self.quiet_after):
            return None
        since_spoken = float("inf") if self.last_spoken is None else now - self.last_spoken
        if self.welcome_at is not None:
            if now - self.welcome_at > WELCOME_WINDOW_SECONDS:
                self.welcome_at = None
            elif since_spoken >= WELCOME_COOLDOWN_SECONDS:
                if scene == "meeting":
                    line = "欢迎加入。需要我帮忙梳理议题时，叫我就好。"
                elif self.stable == 2:
                    line = "欢迎加入！如果互相推荐一件最近喜欢的小事，你们会选什么？"
                else:
                    line = "欢迎加入！想接个轻松的话题，还是先听大家聊聊？"
                return "participant_joined", line
        if (scene == "meeting" or self.last_conversation is None or
                now - self.last_conversation < LULL_SECONDS):
            return None
        # Choose the wording after the device confirms the floor is still free.
        return "conversation_lull", ""

    def spoke(self, reason, now):
        self.last_spoken = now
        self.welcome_at = self.last_conversation = None


@dataclass
class Standby:
    observers: Presence = field(default_factory=Presence)
    wait_empty: bool = False
    voice_after: float = 0.0

    def observe(self, count, now):
        change = self.observers.observe(count, now)
        if count == self.observers.stable == 0:
            self.wait_empty = False
        arrival = count > 0 and count == self.observers.stable and not self.wait_empty
        if arrival:
            self.wait_empty = True
        return change, arrival
