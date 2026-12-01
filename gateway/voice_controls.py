"""Local Chinese voice commands. Invitation replies require an outstanding invitation."""

import re

WAKE_WORD = "破冰小子"
_ACTIONS = {
    "start": ("开始聊天", "开始陪聊", "开始聊吧", "陪我聊聊"),
    "quiet": ("安静", "安静一下", "先别说话", "别说话", "闭嘴"),
    "resume": ("继续陪聊", "继续聊天", "可以说话了"),
    "end": ("结束陪聊", "结束聊天", "退出陪聊", "退出聊天"),
}
CONTROL_PHRASES = {
    prefix + polite + phrase: action
    for action, phrases in _ACTIONS.items() for phrase in phrases
    for prefix in (WAKE_WORD, "你好" + WAKE_WORD) for polite in ("", "请")
}
CONTROL_PHRASES.update({"你好" + WAKE_WORD: "start", WAKE_WORD + "你好": "start"})
DIRECT_CONTROLS = {polite + phrase: action for action in ("quiet", "resume", "end")
                   for phrase in _ACTIONS[action] for polite in ("", "请")}
INVITATION_REPLIES = {
    "好啊": "start", "可以": "start", "可以聊聊": "start", "开始吧": "start", "开始聊天": "start",
    "不需要": "decline", "不用了": "decline", "暂时不用": "decline", "先不聊": "decline",
}


def spoken_control(text: str, *, invited: bool = False, direct: bool = False) -> str | None:
    words = re.sub(r"[\s，。！？、：；,.!?:;]", "", text)
    return (CONTROL_PHRASES.get(words) or (DIRECT_CONTROLS.get(words) if direct else None) or
            (INVITATION_REPLIES.get(words) if invited else None))
