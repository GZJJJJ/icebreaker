import pytest

from activity import Activity
import server
from table_games import CHOICES, RIDDLES, game_command, play
from test_ambient import Socket


def test_riddles_have_progressive_clues_and_rotate_after_an_answer():
    state = Activity().games
    for i in range(len(RIDDLES)):
        state, first = play(state, "travel", game_command("破冰小子，玩猜词！"))
        answers, clues = RIDDLES[state.riddle_index]
        assert clues[0] in first
        assert play(state, "travel", game_command("我猜是苹果"))[0] == state
        for clue in clues[1:]:
            state, text = play(state, "travel", game_command("再给个线索"))
            assert text == clue
        assert play(state, "travel", game_command("再给个线索"))[0] == state
        state, solved = play(state, "travel", game_command(f"我猜是{answers[-1]}。" if i % 2 else "公布答案"))
        assert answers[0] in solved and state.clues_given == 0


def test_theme_cards_and_a_three_line_story_are_isolated_to_the_table():
    a = Activity.from_request({"consent": True, "theme": "film"})
    cards = []
    for _ in CHOICES["film"]:
        a.games, card = play(a.games, a.theme, game_command("来个二选一"))
        cards.append(card)
    assert set(cards) == set(CHOICES["film"])
    a.games, opener = play(a.games, a.theme, game_command("玩故事接龙"))
    for line in ("门背后传来敲门声", "一只猫递来钥匙", "原来它等我很久了"):
        a.games, reply = play(a.games, a.theme, game_command("我接一句，" + line))
    assert opener.split("。")[0] in reply and all(part in reply for part in a.games.story_lines)
    assert play(a.games, a.theme, game_command("读一遍故事"))[1] in reply
    assert len(a.games.story_lines) == 3
    a.end()
    assert a.games.story_index == -1 and not a.games.story_lines


@pytest.mark.asyncio
async def test_directed_game_uses_tts_and_only_commits_after_success(monkeypatch):
    session, ws = server.Session(mock=False), Socket()
    session.activity = Activity.from_request({"consent": True})
    spoken = []

    async def audio(text):
        spoken.append(text)
        return bytes(3200)

    async def fail(text):
        raise RuntimeError()

    monkeypatch.setattr(server, "synthesize_with_fallback", audio)
    question = server.addressed_request("破冰小子，玩猜词。")
    assert question and server.addressed_request("他们在玩猜词。") is None
    await server.run_reply(ws, session, b"", transcript=question)
    assert "猜一样东西" in spoken[0]
    assert any(e["event"] == "tts.end" for e in ws.events)
    assert session.activity.games.clues_given == 1
    monkeypatch.setattr(server, "synthesize_with_fallback", fail)
    await server.run_reply(ws, session, b"", transcript="再给个线索")
    assert session.activity.games.clues_given == 1
    assert any(e.get("code") == "tts_failed" for e in ws.events)
