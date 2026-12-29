#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "local_host.h"

static void test_openers(void)
{
    assert(strcmp(local_host_opener_for("social", "travel"), "先聊个轻松的。要是突然多了三天假，你最想去哪儿放松？") == 0);
    assert(strcmp(local_host_opener_for("social", "film"), "最近哪部电影，你看完就想推荐给朋友？") == 0);
    assert(strcmp(local_host_opener_for("social", "reading"), "有没有哪本书，看完之后你还常想起里面的一句话？") == 0);
    assert(strcmp(local_host_opener_for("social", "general"), "这几天有没有什么小事，想说给大家听？") == 0);

    assert(strcmp(local_host_opener_for("pair", "travel"), "各选一个愿意再去的地方，会是哪里？") == 0);
    assert(strcmp(local_host_opener_for("pair", "film"), "如果互相推荐一部电影，你会选哪部？") == 0);
    assert(strcmp(local_host_opener_for("pair", "reading"), "有没有一个故事，你想分享给对面的人？") == 0);
    assert(strcmp(local_host_opener_for("pair", "general"), "最近有什么小事，你愿意分享？") == 0);

    assert(strcmp(local_host_opener_for("meeting", "travel"), "这次出行，大家最想先定哪一件事？") == 0);
    assert(strcmp(local_host_opener_for("meeting", "film"), "如果一起选片，大家最看重什么？") == 0);
    assert(strcmp(local_host_opener_for("meeting", "reading"), "今天选书，大家想先讨论哪个问题？") == 0);
    assert(strcmp(local_host_opener_for("meeting", "general"), "今天最希望一起解决哪件事？") == 0);

    assert(strcmp(local_host_opener_for("date", "travel"), "散步时，你喜欢随意逛还是先选目的地？") == 0);
    assert(strcmp(local_host_opener_for("date", "film"), "哪部电影适合一个轻松的周末？") == 0);
    assert(strcmp(local_host_opener_for("date", "reading"), "如果带一本书去咖啡馆，你会选哪本？") == 0);
    assert(strcmp(local_host_opener_for("date", "general"), "最近发现了哪家想再去的小店？") == 0);

    assert(local_host_opener_for("unknown", "travel") == NULL);
    assert(local_host_opener_for("social", "unknown") == NULL);
}

static void test_lifecycle_and_idle(void)
{
    local_host_t *h = calloc(1, sizeof(*h));
    assert(h != NULL);
    local_host_init(h);
    assert(h->state == LOCAL_ACTIVITY_NONE);
    assert(!local_host_next_theme(h, 1000));
    assert(!local_host_pause(h, "0123456789abcdef0123456789abcdef", 1000));
    assert(!local_host_set_hints(h, true));

    const char *id1 = "00000000000000000000000000000001";
    const char *id2 = "00000000000000000000000000000002";
    const char *id3 = "00000000000000000000000000000003";

    assert(!local_host_start(h, "invalid", "travel", false, id1, 1000));
    assert(local_host_start(h, "pair", "travel", true, id1, 1000));
    assert(h->state == LOCAL_ACTIVITY_ACTIVE);
    assert(strcmp(local_host_scene_name(h), "pair") == 0);
    assert(strcmp(local_host_theme_name(h), "travel") == 0);
    assert(h->hints_enabled);

    assert(local_host_next_theme(h, 2000));
    assert(strcmp(local_host_theme_name(h), "film") == 0);
    assert(local_host_next_theme(h, 3000));
    assert(strcmp(local_host_theme_name(h), "reading") == 0);
    assert(local_host_next_theme(h, 4000));
    assert(strcmp(local_host_theme_name(h), "general") == 0);
    assert(local_host_next_theme(h, 5000));
    assert(strcmp(local_host_theme_name(h), "travel") == 0);

    assert(local_host_pause(h, id2, 6000));
    assert(h->state == LOCAL_ACTIVITY_PAUSED);
    assert(strcmp(h->activity_id, id2) == 0);
    assert(!local_host_next_theme(h, 7000));
    assert(local_host_set_hints(h, false));
    assert(!h->hints_enabled);

    assert(local_host_resume(h, id3, 8000));
    assert(h->state == LOCAL_ACTIVITY_ACTIVE);
    assert(strcmp(h->activity_id, id3) == 0);

    assert(!local_host_check_idle_timeout(h, 8000 + LOCAL_HOST_IDLE_MS - 1));
    assert(h->state == LOCAL_ACTIVITY_ACTIVE);
    assert(local_host_check_idle_timeout(h, 8000 + LOCAL_HOST_IDLE_MS));
    assert(h->state == LOCAL_ACTIVITY_ENDED);
    assert(h->activity_id[0] == '\0');
    assert(h->history_count == 0);
    assert(h->ambient_count == 0);
    assert(h->earlier_count == 0);

    assert(local_host_start(h, "social", "general", false, id1, 100));
    local_host_remember_ambient(h, "今天天气不错", 200);
    local_host_remember_turn(h, "你好", "你好！", 300);
    local_host_end(h);
    assert(h->state == LOCAL_ACTIVITY_ENDED);
    assert(h->history_count == 0 && h->ambient_count == 0 && h->earlier_count == 0);
    free(h);
}

static void test_memory_and_bigram_context(void)
{
    local_host_t *h = calloc(1, sizeof(*h));
    assert(h != NULL);
    assert(local_host_start(h, "social", "travel", false, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1000));

    local_host_remember_ambient(h, "我去年秋天去京都看枫叶和古寺", 1100);
    local_host_remember_ambient(h, "完全无关的咖啡豆烘焙聊天气氛", 1200);
    for (int i = 0; i < 12; ++i) {
        char buf[64];
        snprintf(buf, sizeof(buf), "普通闲聊片段编号%d", i);
        local_host_remember_ambient(h, buf, 1300 + i);
    }
    assert(h->ambient_count == LOCAL_HOST_MAX_AMBIENT);
    assert(h->earlier_count == 2);

    for (int i = 0; i < 7; ++i) {
        char u[64], a[64];
        snprintf(u, sizeof(u), "问题%d", i);
        snprintf(a, sizeof(a), "回答%d", i);
        local_host_remember_turn(h, u, a, 2000 + i);
    }
    assert(h->history_count == LOCAL_HOST_MAX_HISTORY_MSGS);
    assert(h->earlier_count == 3);

    char *ctx = malloc(8192);
    assert(ctx != NULL);
    local_host_build_context(h, "还记得刚才谁提到京都枫叶吗", ctx, 8192);
    assert(strstr(ctx, "京都看枫叶") != NULL);
    assert(strstr(ctx, "烘焙聊天气氛") == NULL);
    assert(strstr(ctx, "普通闲聊片段编号11") != NULL);
    free(ctx);
    free(h);
}

static void test_addressed_request(void)
{
    char q[256];
    assert(local_host_addressed_request("破冰小子，推荐一个周末活动", q, sizeof(q)));
    assert(strcmp(q, "推荐一个周末活动") == 0);

    assert(local_host_addressed_request("  你好，破冰小子：帮我们换个话题！ ", q, sizeof(q)));
    assert(strcmp(q, "帮我们换个话题！") == 0);

    assert(local_host_addressed_request("破冰小子，明天去西湖合适吗？", q, sizeof(q)));
    assert(strcmp(q, "明天去西湖合适吗？") == 0);

    assert(!local_host_addressed_request("周末想去哪儿？", q, sizeof(q)));
    assert(!local_host_addressed_request("破冰小子刚才说要去京都", q, sizeof(q)));
    assert(!local_host_addressed_request("破冰小子，为什么", q, sizeof(q)));
    assert(!local_host_addressed_request("破冰小子，好", q, sizeof(q)));
    assert(!local_host_addressed_request("破冰小子，今天天气真不错啊", q, sizeof(q)));
}

static void test_json_helpers(void)
{
    local_host_t *h = calloc(1, sizeof(*h));
    assert(h != NULL);
    assert(local_host_start(h, "date", "film", true, "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", 100));
    local_host_remember_ambient(h, "大家都喜欢喜剧片", 200);
    local_host_remember_turn(h, "推荐部电影", "可以试试《白日梦想家》。", 300);

    char *llm_req = local_host_build_llm_request(h, "Qwen/Qwen2.5-7B-Instruct", "再推荐一部", false, 0);
    assert(llm_req != NULL);
    cJSON *parsed = cJSON_Parse(llm_req);
    assert(parsed != NULL);
    assert(strcmp(cJSON_GetObjectItem(parsed, "model")->valuestring, "Qwen/Qwen2.5-7B-Instruct") == 0);
    assert(cJSON_IsFalse(cJSON_GetObjectItem(parsed, "stream")));
    cJSON *msgs = cJSON_GetObjectItem(parsed, "messages");
    assert(cJSON_GetArraySize(msgs) == 5);
    cJSON_Delete(parsed);
    cJSON_free(llm_req);

    char *tts_req = local_host_build_tts_request("FunAudioLLM/CosyVoice2-0.5B", "FunAudioLLM/CosyVoice2-0.5B:anna", "你好");
    assert(tts_req != NULL);
    parsed = cJSON_Parse(tts_req);
    assert(parsed != NULL);
    assert(strcmp(cJSON_GetObjectItem(parsed, "response_format")->valuestring, "pcm") == 0);
    assert(cJSON_GetObjectItem(parsed, "sample_rate")->valueint == 24000);
    cJSON_Delete(parsed);
    cJSON_free(tts_req);

    char out[128];
    assert(local_host_parse_asr_response("{\"text\":\"  你好世界  \"}", out, sizeof(out)));
    assert(strcmp(out, "你好世界") == 0);
    assert(local_host_parse_asr_response("{\"text\":\"\"}", out, sizeof(out)));
    assert(out[0] == '\0');
    assert(local_host_parse_asr_response("{\"choices\":[{\"message\":{\"content\":\"  破冰小子你好  \"}}]}", out, sizeof(out)));
    assert(strcmp(out, "破冰小子你好") == 0);
    assert(local_host_parse_asr_response("{\"choices\":[{\"message\":{\"content\":\"\"}}]}", out, sizeof(out)));
    assert(out[0] == '\0');
    assert(local_host_parse_asr_response("{\"choices\":[{\"message\":{\"content\":[{\"text\":\"  你好  \"}]}}]}", out, sizeof(out)));
    assert(strcmp(out, "你好") == 0);
    assert(!local_host_parse_asr_response("not json", out, sizeof(out)));

    char *bl_tts = local_host_build_bailian_tts_request("qwen3-tts-flash", "Cherry", "你好");
    assert(bl_tts != NULL);
    parsed = cJSON_Parse(bl_tts);
    assert(parsed != NULL);
    assert(strcmp(cJSON_GetObjectItem(parsed, "model")->valuestring, "qwen3-tts-flash") == 0);
    cJSON *bl_in = cJSON_GetObjectItem(parsed, "input");
    assert(strcmp(cJSON_GetObjectItem(bl_in, "voice")->valuestring, "Cherry") == 0);
    assert(strcmp(cJSON_GetObjectItem(bl_in, "language_type")->valuestring, "Chinese") == 0);
    cJSON_Delete(parsed);
    cJSON_free(bl_tts);

    char url_buf[128];
    assert(local_host_parse_bailian_tts_url("{\"output\":{\"audio\":{\"url\":\"https://cdn.example/a.wav\"}}}", url_buf, sizeof(url_buf)));
    assert(strcmp(url_buf, "https://cdn.example/a.wav") == 0);
    assert(!local_host_parse_bailian_tts_url("{\"output\":{\"audio\":{}}}", url_buf, sizeof(url_buf)));
    assert(!local_host_parse_bailian_tts_url("not json", url_buf, sizeof(url_buf)));

    uint8_t wav[50] = {
        'R','I','F','F', 42,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0xc0,0x5d,0,0, 0x80,0xbb,0,0, 2,0, 16,0,
        'd','a','t','a', 0xff,0xff,0xff,0x7f,
        1,2,3,4,5,6
    };
    size_t pcm_off = 0;
    assert(local_host_strip_wav_header(wav, sizeof(wav), &pcm_off));
    assert(pcm_off == 44);
    assert(!local_host_strip_wav_header(wav, 44, &pcm_off));
    assert(!local_host_strip_wav_header(wav, 10, &pcm_off));

    uint8_t wav_extra[62] = {
        'R','I','F','F', 54,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0xc0,0x5d,0,0, 0x80,0xbb,0,0, 2,0, 16,0,
        'L','I','S','T', 3,0,0,0, 'a','b','c',0,
        'd','a','t','a', 6,0,0,0,
        1,2,3,4,5,6
    };
    assert(local_host_strip_wav_header(wav_extra, sizeof(wav_extra), &pcm_off));
    assert(pcm_off == 56);

    assert(local_host_parse_llm_response("{\"choices\":[{\"message\":{\"content\":\"  去公园散步吧  \"}}]}", out, sizeof(out)));
    assert(strcmp(out, "去公园散步吧") == 0);
    assert(!local_host_parse_llm_response("{\"choices\":[{\"message\":{\"content\":\"  \"}}]}", out, sizeof(out)));
    assert(!local_host_parse_llm_response("{}", out, sizeof(out)));
    free(h);
}

static void test_vision_state_and_hints(void)
{
    local_host_t *h = calloc(1, sizeof(*h));
    assert(h != NULL);
    local_host_init(h);
    assert(h->visible_faces == -1 && !h->vision_enabled);
    assert(!local_host_set_vision(h, true));

    const char *id1 = "11111111111111111111111111111111";
    const char *id2 = "22222222222222222222222222222222";
    const char *id3 = "33333333333333333333333333333333";

    assert(local_host_start(h, "pair", "travel", true, id1, 1000));
    assert(local_host_set_vision(h, true));
    assert(h->vision_enabled && h->visible_faces == -1);

    local_host_record_faces(h, 0, 2000);
    assert(local_host_vision_blocks_hint(h, 2000 + LOCAL_HOST_SCENE_MAX_AGE_MS));
    assert(!local_host_vision_blocks_hint(h, 2000 + LOCAL_HOST_SCENE_MAX_AGE_MS + 1));
    local_host_expire_observation(h, 2000 + LOCAL_HOST_SCENE_MAX_AGE_MS + 1);
    assert(h->visible_faces == -1);

    local_host_record_faces(h, 2, 5000);
    char *req_pair = local_host_build_llm_request(h, "Qwen/Qwen2.5-7B-Instruct", "", true, 25000);
    assert(req_pair != NULL);
    assert(strstr(req_pair, "双人聊天") != NULL);
    cJSON_free(req_pair);

    assert(local_host_pause(h, id2, 6000));
    assert(!h->vision_enabled && h->visible_faces == -1);
    assert(!local_host_set_vision(h, true));
    assert(local_host_resume(h, id3, 7000));
    assert(!h->vision_enabled && h->visible_faces == -1);

    assert(local_host_start(h, "social", "film", true, id1, 8000));
    assert(local_host_set_vision(h, true));
    local_host_record_faces(h, 3, 9000);
    char *req_social = local_host_build_llm_request(h, "Qwen/Qwen2.5-7B-Instruct", "", true, 25000);
    assert(req_social != NULL);
    assert(strstr(req_social, "同桌聊天") != NULL);
    cJSON_free(req_social);

    local_host_end(h);
    assert(!h->vision_enabled && h->visible_faces == -1);
    free(h);
}

int main(void)
{
    test_openers();
    test_lifecycle_and_idle();
    test_memory_and_bigram_context();
    test_addressed_request();
    test_json_helpers();
    test_vision_state_and_hints();
    puts("PASS: local_host unit tests");
    return 0;
}
