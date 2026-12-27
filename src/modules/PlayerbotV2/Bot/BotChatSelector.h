#pragma once

#include "BotTypes.h"
#include "Random.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Playerbot::V2::ChatSelector
{

inline std::string NormalizeAscii(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    bool last_space = true;

    auto push_char = [&](char ch)
    {
        if (std::isalnum(static_cast<unsigned char>(ch)))
        {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            last_space = false;
        }
        else if (!last_space)
        {
            out.push_back(' ');
            last_space = true;
        }
    };

    for (std::size_t i = 0; i < in.size(); ++i)
    {
        unsigned char const c = static_cast<unsigned char>(in[i]);
        if (c == 0xC3 && i + 1 < in.size())
        {
            unsigned char const c2 = static_cast<unsigned char>(in[++i]);
            char folded = 0;
            // UTF-8 Latin-1 Supplement letters (both uppercase 0x80..0x9F and lowercase 0xA0..0xBF)
            if (c2 >= 0x80 && c2 <= 0x85) folded = 'a';
            else if (c2 == 0x87) folded = 'c';
            else if (c2 >= 0x88 && c2 <= 0x8B) folded = 'e';
            else if (c2 >= 0x8C && c2 <= 0x8F) folded = 'i';
            else if (c2 == 0x91) folded = 'n';
            else if (c2 >= 0x92 && c2 <= 0x96) folded = 'o';
            else if (c2 >= 0x99 && c2 <= 0x9C) folded = 'u';
            else if (c2 >= 0xA0 && c2 <= 0xA5) folded = 'a';
            else if (c2 == 0xA7) folded = 'c';
            else if (c2 >= 0xA8 && c2 <= 0xAB) folded = 'e';
            else if (c2 >= 0xAC && c2 <= 0xAF) folded = 'i';
            else if (c2 == 0xB1) folded = 'n';
            else if (c2 >= 0xB2 && c2 <= 0xB6) folded = 'o';
            else if (c2 >= 0xB9 && c2 <= 0xBC) folded = 'u';
            if (folded)
                push_char(folded);
            else if (!last_space)
            {
                out.push_back(' ');
                last_space = true;
            }
            continue;
        }
        if (c >= 0x80)
        {
            if (!last_space)
            {
                out.push_back(' ');
                last_space = true;
            }
            continue;
        }
        push_char(static_cast<char>(c));
    }

    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

inline bool IsStopword(std::string_view word)
{
    static const std::unordered_set<std::string_view> kStopwords = {
        "oi", "ola", "eae", "opa", "hey", "hi", "alguem", "aqui", "ali", "onde",
        "para", "pra", "pro", "com", "sem", "que", "qual", "quem", "como", "voce",
        "vcs", "nao", "sim", "uma", "uns", "por", "dos", "das", "tem", "esta",
        "estao", "tudo", "bem", "bom", "boa", "bora", "vamos", "quero", "ajuda",
        "grupo", "party", "quest", "the", "and", "for", "you", "are", "any",
        "anyone", "here", "where", "with", "from", "this", "that", "have"
    };
    return kStopwords.contains(word);
}

inline bool IsGenericPlaceWord(std::string_view word)
{
    static const std::unordered_set<std::string_view> kGeneric = {
        "forest", "floresta", "vale", "valley", "vila", "city", "cidade",
        "lake", "lago", "hill", "mountains", "serra", "abbey", "abadia",
        "camp", "acampamento"
    };
    return kGeneric.contains(word);
}

inline std::vector<std::string> Tokenize(std::string_view normalized, bool drop_stopwords = true)
{
    std::vector<std::string> tokens;
    std::size_t start = 0;
    while (start < normalized.size())
    {
        std::size_t const end = normalized.find(' ', start);
        std::size_t const len = (end == std::string_view::npos) ? (normalized.size() - start) : (end - start);
        if (len > 0)
        {
            std::string_view tok = normalized.substr(start, len);
            if (!drop_stopwords || !IsStopword(tok))
                tokens.emplace_back(tok);
        }
        if (end == std::string_view::npos)
            break;
        start = end + 1;
    }
    return tokens;
}

inline bool LevenshteinAtMost1(std::string_view a, std::string_view b)
{
    std::size_t const na = a.size();
    std::size_t const nb = b.size();
    if (na > nb + 1 || nb > na + 1)
        return false;
    if (na == nb)
    {
        int diffs = 0;
        for (std::size_t i = 0; i < na; ++i)
        {
            if (a[i] != b[i] && ++diffs > 1)
                return false;
        }
        return true;
    }
    std::string_view const& shorter = (na < nb) ? a : b;
    std::string_view const& longer  = (na < nb) ? b : a;
    std::size_t i = 0, j = 0;
    bool skipped = false;
    while (i < shorter.size() && j < longer.size())
    {
        if (shorter[i] == longer[j])
        {
            ++i;
            ++j;
        }
        else
        {
            if (skipped)
                return false;
            skipped = true;
            ++j;
        }
    }
    return true;
}

inline int MatchNameScore(std::vector<std::string> const& tokens, std::string_view bot_name, char const** out_reason = nullptr)
{
    std::string norm_full = NormalizeAscii(bot_name);
    std::size_t const sp = norm_full.find(' ');
    std::string_view name = (sp == std::string::npos) ? std::string_view(norm_full) : std::string_view(norm_full).substr(0, sp);
    if (name.size() < 2)
        return 0;

    int best = 0;
    char const* reason = "";
    for (std::string const& t : tokens)
    {
        if (t == name)
        {
            if (out_reason) *out_reason = "name_exact";
            return 100;
        }
        if (name.rfind(t, 0) == 0 && ((t.size() >= 4 && t.size() * 2 >= name.size()) || (t.size() >= 3 && name.size() <= 5)))
        {
            if (best < 80)
            {
                best = 80;
                reason = "name_prefix";
            }
        }
        else if (t.size() >= 4 && name.size() >= 4 && t[0] == name[0] && LevenshteinAtMost1(t, name))
        {
            if (best < 65)
            {
                best = 65;
                reason = "name_typo";
            }
        }
    }
    if (out_reason && best > 0)
        *out_reason = reason;
    return best;
}

inline std::vector<std::string> ExpandPlaceTokens(std::vector<std::string> const& tokens)
{
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 10> kAbbr = {{
        { "sw", "stormwind" },
        { "gs", "goldshire" },
        { "if", "ironforge" },
        { "org", "orgrimmar" },
        { "uc", "undercity" },
        { "tb", "thunder bluff" },
        { "dm", "deadmines" },
        { "wc", "wailing caverns" },
        { "ns", "northshire" },
        { "cl", "crystal lake" }
    }};
    std::vector<std::string> out;
    out.reserve(tokens.size() + 4);
    for (std::string const& t : tokens)
    {
        out.push_back(t);
        for (auto const& [abbr, expansion] : kAbbr)
        {
            if (t == abbr)
            {
                for (std::string& w : Tokenize(expansion, false))
                    out.push_back(std::move(w));
                break;
            }
        }
    }
    return out;
}

inline int MatchPlaceScore(std::vector<std::string> const& expanded_tokens,
                           std::string_view area_ptbr,
                           std::string_view area_enus,
                           std::string_view zone_ptbr,
                           std::string_view zone_enus,
                           std::string* out_reason = nullptr)
{
    std::vector<std::string> place_words;
    std::string_view const sources[4] = { area_ptbr, area_enus, zone_ptbr, zone_enus };
    for (std::string_view src : sources)
    {
        if (src.empty())
            continue;
        std::string norm = NormalizeAscii(src);
        for (std::string& w : Tokenize(norm, false))
        {
            if (w.size() >= 4 && !IsGenericPlaceWord(w))
                place_words.push_back(std::move(w));
        }
    }
    if (place_words.empty())
        return 0;

    int best = 0;
    std::string best_tok;
    std::string best_kind;
    for (std::string const& t : expanded_tokens)
    {
        if (t.size() < 4)
            continue;
        for (std::string const& pw : place_words)
        {
            if (t == pw)
            {
                if (best < 45)
                {
                    best = 45;
                    best_kind = "place_exact";
                    best_tok = t;
                }
            }
            else if (pw.rfind(t, 0) == 0)
            {
                if (best < 35)
                {
                    best = 35;
                    best_kind = "place_prefix";
                    best_tok = t;
                }
            }
            else if (t.size() >= 5 && pw.size() >= 5 && t[0] == pw[0] && LevenshteinAtMost1(t, pw))
            {
                if (best < 30)
                {
                    best = 30;
                    best_kind = "place_typo";
                    best_tok = t;
                }
            }
        }
    }
    if (out_reason && best > 0)
        *out_reason = best_kind + ":" + best_tok;
    return best;
}

struct Candidate
{
    BotId id = 0;
    std::string name;
    std::string area_ptbr;
    std::string area_enus;
    std::string zone_ptbr;
    std::string zone_enus;
    uint32 area_id = 0;
    uint32 zone_id = 0;
    float dist_yd = -1.0f;
    uint8 level = 1;
    uint8 verbosity = 2;
    bool same_group = false;
    bool is_targeted = false;
    uint8 guild_rank = 255;
};

struct Context
{
    std::string_view raw_msg;
    uint32 sender_area_id = 0;
    uint32 sender_zone_id = 0;
    uint8 sender_level = 1;
    uint32 continue_window_ms = 90000;
    uint32 fatigue_window_ms = 180000;
};

struct ChannelState
{
    BotId last_bot_id = 0;
    uint32 last_reply_ms = 0;
    uint8 consecutive_replies = 0;
    std::unordered_map<BotId, uint32> bot_last_spoke_ms;
};

struct PickResult
{
    BotId chosen = 0;
    bool direct_mention = false;
    int score = 0;
    std::string reason;
};

inline PickResult Pick(std::vector<Candidate> const& cands, Context const& ctx, ChannelState const& state, uint32 now_ms)
{
    if (cands.empty())
        return {};

    std::string const norm = NormalizeAscii(ctx.raw_msg);
    std::vector<std::string> const tokens = Tokenize(norm, true);
    std::vector<std::string> const expanded_tokens = ExpandPlaceTokens(tokens);

    // Pass 1: direct target or name similarity
    int best_direct_score = 0;
    Candidate const* best_direct = nullptr;
    std::string best_direct_reason;

    for (Candidate const& c : cands)
    {
        int score = 0;
        std::string reason;
        if (c.is_targeted)
        {
            score = 120;
            reason = "target";
        }
        else
        {
            char const* r = nullptr;
            int const nscore = MatchNameScore(tokens, c.name, &r);
            if (nscore >= 65)
            {
                score = nscore;
                reason = r ? std::string(r) : std::string("name");
            }
        }
        if (score == 0)
            continue;

        bool better = false;
        if (!best_direct)
            better = true;
        else if (score != best_direct_score)
            better = (score > best_direct_score);
        else if ((c.id == state.last_bot_id) != (best_direct->id == state.last_bot_id))
            better = (c.id == state.last_bot_id);
        else if (c.dist_yd >= 0.0f && (best_direct->dist_yd < 0.0f || c.dist_yd < best_direct->dist_yd))
            better = true;

        if (better)
        {
            best_direct = &c;
            best_direct_score = score;
            best_direct_reason = std::move(reason);
        }
    }

    if (best_direct)
        return PickResult{ best_direct->id, true, best_direct_score, std::move(best_direct_reason) };

    // Pass 2: weighted scoring across all candidates
    struct Scored
    {
        BotId id;
        int weight;
        std::string reason;
    };
    std::vector<Scored> scored;
    scored.reserve(cands.size());

    for (Candidate const& c : cands)
    {
        int w = 10;
        std::string reason = "base";

        std::string place_reason;
        int const pscore = MatchPlaceScore(expanded_tokens, c.area_ptbr, c.area_enus, c.zone_ptbr, c.zone_enus, &place_reason);
        if (pscore > 0)
        {
            w += pscore;
            reason = place_reason;
        }

        bool const is_continuity = (state.last_bot_id != 0 && c.id == state.last_bot_id && state.last_reply_ms != 0 &&
                                    now_ms - state.last_reply_ms <= ctx.continue_window_ms);
        if (is_continuity)
        {
            if (state.consecutive_replies >= 2)
                w -= 15;
            else
            {
                w += 35;
                if (pscore == 0)
                    reason = "continuity";
            }
        }

        if (ctx.sender_area_id && c.area_id == ctx.sender_area_id)
        {
            w += 20;
            if (reason == "base")
                reason = "same_area";
        }
        else if (c.dist_yd >= 0.0f && c.dist_yd < 250.0f)
        {
            w += 10;
            if (reason == "base")
                reason = "nearby";
        }

        if (c.same_group)
        {
            w += 25;
            if (reason == "base")
                reason = "same_group";
        }

        if (std::abs(int(c.level) - int(ctx.sender_level)) <= 4)
            w += 10;

        if (c.verbosity >= 3)
            w += 8;
        else if (c.verbosity <= 1)
            w -= 5;

        if (!is_continuity || state.consecutive_replies >= 2)
        {
            if (auto it = state.bot_last_spoke_ms.find(c.id);
                it != state.bot_last_spoke_ms.end() && it->second != 0 && now_ms - it->second <= ctx.fatigue_window_ms)
            {
                w -= 25;
            }
        }

        scored.push_back(Scored{ c.id, std::max(w, 1), std::move(reason) });
    }

    // Shuffle before sorting so equal-weight candidates vary naturally
    for (std::size_t i = scored.size(); i > 1; --i)
        std::swap(scored[i - 1], scored[urand(0, uint32(i - 1))]);
    std::stable_sort(scored.begin(), scored.end(), [](Scored const& a, Scored const& b) { return a.weight > b.weight; });

    std::size_t const pool_size = std::min<std::size_t>(5, scored.size());
    uint32 total = 0;
    for (std::size_t i = 0; i < pool_size; ++i)
        total += uint32(scored[i].weight);

    uint32 roll = total > 0 ? urand(0, total - 1) : 0;
    std::size_t pick_idx = 0;
    for (std::size_t i = 0; i < pool_size; ++i)
    {
        uint32 const wi = uint32(scored[i].weight);
        if (roll < wi)
        {
            pick_idx = i;
            break;
        }
        roll -= wi;
    }

    return PickResult{ scored[pick_idx].id, false, scored[pick_idx].weight, std::move(scored[pick_idx].reason) };
}

inline void RecordReply(ChannelState& state, BotId bot_id, uint32 now_ms, uint32 continue_window_ms)
{
    uint32 const stamp = now_ms ? now_ms : 1u;
    if (state.last_bot_id == bot_id && state.last_reply_ms != 0 && now_ms - state.last_reply_ms <= continue_window_ms)
        state.consecutive_replies = static_cast<uint8>(std::min<uint32>(state.consecutive_replies + 1u, 255u));
    else
        state.consecutive_replies = 1;

    state.last_bot_id = bot_id;
    state.last_reply_ms = stamp;
    if (state.bot_last_spoke_ms.size() > 128)
        state.bot_last_spoke_ms.clear();
    state.bot_last_spoke_ms[bot_id] = stamp;
}

} // namespace Playerbot::V2::ChatSelector
