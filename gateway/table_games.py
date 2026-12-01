"""Short spoken games for one table. A turn is committed after TTS is sent."""

from dataclasses import dataclass, replace
import re
import secrets


CHOICES = {
    "travel": ("坐慢车看一路风景，还是坐早班车看目的地的日出？",
               "带一张十年前的地图出门，还是只听当地人的指路？",
               "住一晚会摇晃的树屋，还是住一晚听得见海浪的灯塔？"),
    "film": ("给电影里的反派改一句台词，还是给配角加一场戏？",
             "带一件电影道具回家，还是去电影里的小店吃顿饭？",
             "先听一段配乐猜电影，还是只看一个背影猜角色？"),
    "reading": ("走进童年读过的一本书，还是收到书中角色写给你的信？",
                "读一本结尾被撕掉的书，还是一本从中间才开始的书？",
                "和作者换一个结局，还是跟配角出走一章？"),
    "general": ("明天能听懂猫说话，还是能听懂街边的树说话？",
                "把喜欢的一天重过一遍，还是提前尝一口十年后的早餐？",
                "开一家只在雨天营业的店，还是一家只在夜里开门的花店？"),
}
# Each answer has three progressively more specific clues and optional spoken aliases.
RIDDLES = (
    (("指南针", "指北针", "罗盘"), ("我有一根特别固执的针。", "你转个身，它还惦记原来的方向。", "迷路时，我能帮你找北。")),
    (("书签",), ("我记得你昨天停在哪里。", "我常被两页纸夹着。", "下次打开书，我替你找到那一页。")),
    (("爆米花",), ("我长大时会发出声音。", "我的老家在玉米棒上。", "电影院里，我常装在纸桶里。")),
    (("影子", "影儿"), ("我能变高变矮，却从来不用换衣服。", "你跑的时候，我常常也在跑。", "灯光一关，我就不见了。")),
    (("拉链", "拉锁"), ("我有两排牙齿，却从来不吃饭。", "小小的车头一过，我就合拢。", "外套和背包上常有我。")),
)
STORY_STARTS = ("末班地铁的终点站，今晚突然多了一站。", "邮差送来一封明天才会寄出的信。",
                "打烊前，一个雨滴走进了修伞铺。")
GAME_PHRASES = {
    "choices": ("来个二选一", "玩二选一", "二选一", "再来个二选一"),
    "riddle": ("玩猜词", "来个猜词", "来猜词", "再来一道猜词"),
    "clue": ("给个线索", "再给个线索", "再来个线索", "下一条线索"),
    "reveal": ("公布答案", "揭晓答案"),
    "story": ("玩故事接龙", "来个故事接龙", "故事接龙"),
    "read": ("读一下故事", "读出故事", "读一遍故事"),
}
GAME_PREFIXES = (("我猜是", "guess"), ("我猜", "guess"), ("我接一句", "append"))


def spoken_game_phrases():
    phrases = [phrase for options in GAME_PHRASES.values() for phrase in options]
    for aliases, _ in RIDDLES:
        for answer in aliases:
            phrases.extend(("我猜" + answer, "我猜是" + answer))
    return phrases


@dataclass(frozen=True)
class TableGames:
    choice_theme: str = ""
    choice_index: int = -1
    riddle_index: int = -1
    clues_given: int = 0
    story_index: int = -1
    story_lines: tuple[str, ...] = ()


def game_command(text):
    words = re.sub(r"^(?:你好[，,、 ]*)?破冰小子[，,、：:！! ]*", "", text.strip())
    words = re.sub(r"^(?:请你|请|帮我们|给我们)[，, ]*", "", words).strip(" ，。！？,.!?")
    for name, phrases in GAME_PHRASES.items():
        if words in phrases:
            return name, ""
    for prefix, name in GAME_PREFIXES:
        if words.startswith(prefix):
            content = words[len(prefix):].strip(" ，、。！？,.:：!?")
            if content:
                return name, content
    return None


def next_card(current, size):
    return secrets.randbelow(size) if current < 0 else (current + 1) % size


def play(state, theme, command):
    name, content = command
    if name == "choices":
        cards = CHOICES[theme]
        index = next_card(state.choice_index if theme == state.choice_theme else -1, len(cards))
        return replace(state, choice_index=index, choice_theme=theme), cards[index]
    if name == "riddle":
        index = next_card(state.riddle_index, len(RIDDLES))
        return (replace(state, riddle_index=index, clues_given=1),
                f"猜一样东西。{RIDDLES[index][1][0]} 可以说“我猜……”或“再给个线索”。")
    if name in {"clue", "guess", "reveal"}:
        if not state.clues_given:
            return state, "这桌还没有谜题，说“玩猜词”就能开一局。"
        answers, clues = RIDDLES[state.riddle_index]
        if name == "reveal" or (name == "guess" and content in answers):
            lead = "猜中了" if name == "guess" else "揭晓啦"
            return replace(state, clues_given=0), f"{lead}，是{answers[0]}！"
        if name == "guess":
            return state, "还差一点。可以再猜，也可以让我给个线索。"
        if state.clues_given == len(clues):
            return state, "三条线索都给齐了。想听谜底，就说“公布答案”。"
        return replace(state, clues_given=state.clues_given + 1), clues[state.clues_given]
    if name == "story":
        index = next_card(state.story_index, len(STORY_STARTS))
        return (replace(state, story_index=index, story_lines=()),
                f"{STORY_STARTS[index]} 用“我接一句”续写，咱们三句收尾。")
    if state.story_index < 0:
        return state, "说“玩故事接龙”，我来起个头。"
    if name == "read":
        return state, STORY_STARTS[state.story_index] + "".join(state.story_lines)
    if len(state.story_lines) == 3:
        return state, "这篇已经写完啦。可以让我读一遍故事，或者重新玩故事接龙。"
    if len(content) > 15:
        return state, "这一句有点长，能缩成十五个字以内吗？"
    lines = (*state.story_lines, content + "。")
    state = replace(state, story_lines=lines)
    prompt = {1: "接上了。下一句，谁来添个意外？", 2: "还剩最后一句，给它一个结局吧。"}
    return state, prompt.get(len(lines)) or ("故事写成啦！" + STORY_STARTS[state.story_index] + "".join(lines))
