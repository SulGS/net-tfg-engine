#include "AsepriteSheet.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>

namespace Anim
{
using json = nlohmann::json;

int SpriteSheetData::FindFrame(const std::string& name) const
{
    for (size_t i = 0; i < frames.size(); ++i) if (frames[i].name == name) return static_cast<int>(i);
    return -1;
}

std::vector<ClipPtr> SpriteSheetData::MakeClips() const
{
    std::vector<ClipPtr> clips;
    auto build = [&](const std::string& name, const std::vector<int>& order, bool loop) {
        auto c = std::make_shared<AnimationClip>();
        c->name = name;
        c->loop = loop;
        c->frames.interpolation = Interpolation::Step;
        float t = 0.0f;
        for (int f : order) {
            if (f < 0 || f >= static_cast<int>(frames.size())) continue;
            c->frames.times.push_back(t);
            c->frames.values.push_back(f);
            t += frames[f].duration;
        }
        c->duration = t;
        clips.push_back(c);
    };

    std::vector<int> all(frames.size());
    for (size_t i = 0; i < frames.size(); ++i) all[i] = static_cast<int>(i);
    build("", all, true);

    for (const SpriteTag& tag : tags) {
        std::vector<int> fwd;
        for (int f = std::min(tag.from, tag.to); f <= std::max(tag.from, tag.to); ++f) fwd.push_back(f);
        std::vector<int> rev(fwd.rbegin(), fwd.rend());
        std::vector<int> once;
        switch (tag.direction) {
        case SpriteTag::Direction::Forward: once = fwd; break;
        case SpriteTag::Direction::Reverse: once = rev; break;
        case SpriteTag::Direction::PingPong:          // 1 2 3 2: the ends are not repeated within a loop
            once = fwd;
            for (size_t i = fwd.size() > 2 ? fwd.size() - 2 : fwd.size(); i > 0 && fwd.size() > 2; --i) once.push_back(fwd[i]);
            break;
        case SpriteTag::Direction::PingPongReverse:
            once = rev;
            for (size_t i = rev.size() > 2 ? rev.size() - 2 : rev.size(); i > 0 && rev.size() > 2; --i) once.push_back(rev[i]);
            break;
        }
        // A finite repeat count plays that many times and holds the last frame.
        std::vector<int> order;
        const int times = tag.repeat > 0 ? tag.repeat : 1;
        for (int r = 0; r < times; ++r) order.insert(order.end(), once.begin(), once.end());
        build(tag.name, order, tag.repeat == 0);
    }
    return clips;
}

std::shared_ptr<SpriteSheetData> SpriteSheetData::Parse(const uint8_t* data, size_t size, std::string& err)
{
    json j = json::parse(data, data + size, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("frames") || !j.contains("meta")) {
        err = "not an Aseprite sprite sheet (needs \"frames\" and \"meta\")";
        return nullptr;
    }
    auto sheet = std::make_shared<SpriteSheetData>();
    const json& meta = j["meta"];
    std::string image = meta.value("image", "");
    const size_t slash = image.find_last_of("/\\");
    sheet->image = slash == std::string::npos ? image : image.substr(slash + 1);
    if (meta.contains("size")) sheet->imageSize = { meta["size"].value("w", 0), meta["size"].value("h", 0) };

    auto readFrame = [&](const std::string& name, const json& f) {
        SpriteFrame fr;
        fr.name = name;
        if (f.contains("frame")) fr.rect = { f["frame"].value("x", 0), f["frame"].value("y", 0), f["frame"].value("w", 0), f["frame"].value("h", 0) };
        fr.sourceSize = f.contains("sourceSize") ? glm::ivec2(f["sourceSize"].value("w", fr.rect.z), f["sourceSize"].value("h", fr.rect.w))
                                                 : glm::ivec2(fr.rect.z, fr.rect.w);
        if (f.contains("spriteSourceSize")) fr.offset = { f["spriteSourceSize"].value("x", 0), f["spriteSourceSize"].value("y", 0) };
        fr.duration = f.value("duration", 100) / 1000.0f;
        if (f.value("rotated", false)) err = "rotated frames are not supported (export without \"Rotated\")";
        sheet->frames.push_back(fr);
    };
    const json& frames = j["frames"];
    if (frames.is_array()) {
        for (const json& f : frames) readFrame(f.value("filename", ""), f);
    }
    else if (frames.is_object()) {
        // Hash: insertion order is the frame order (nlohmann's json sorts keys, so read the order from the text).
        std::vector<std::pair<size_t, std::string>> order;
        const std::string text(reinterpret_cast<const char*>(data), size);
        for (auto it = frames.begin(); it != frames.end(); ++it) {
            const size_t at = text.find("\"" + it.key() + "\"");
            order.emplace_back(at, it.key());
        }
        std::sort(order.begin(), order.end());
        for (const auto& [at, key] : order) readFrame(key, frames[key]);
    }

    if (meta.contains("frameTags"))
        for (const json& t : meta["frameTags"]) {
            SpriteTag tag;
            tag.name = t.value("name", "");
            tag.from = t.value("from", 0);
            tag.to = t.value("to", tag.from);
            const std::string dir = t.value("direction", "forward");
            tag.direction = dir == "reverse" ? SpriteTag::Direction::Reverse
                          : dir == "pingpong" ? SpriteTag::Direction::PingPong
                          : dir == "pingpong_reverse" ? SpriteTag::Direction::PingPongReverse
                          : SpriteTag::Direction::Forward;
            if (t.contains("repeat")) {
                // Aseprite writes it as a string ("2").
                const json& r = t["repeat"];
                tag.repeat = r.is_string() ? std::atoi(r.get<std::string>().c_str()) : r.is_number() ? r.get<int>() : 0;
            }
            sheet->tags.push_back(tag);
        }

    // The first slice with a pivot: its pivot relative to its bounds, as a fraction of the frame (y up).
    if (meta.contains("slices"))
        for (const json& s : meta["slices"]) {
            if (!s.contains("keys") || s["keys"].empty()) continue;
            const json& k = s["keys"][0];
            if (!k.contains("pivot") || sheet->frames.empty()) continue;
            const glm::ivec2 src = sheet->frames[0].sourceSize;
            const float px = static_cast<float>(k["bounds"].value("x", 0) + k["pivot"].value("x", 0));
            const float py = static_cast<float>(k["bounds"].value("y", 0) + k["pivot"].value("y", 0));
            if (src.x > 0 && src.y > 0) {
                sheet->pivot = { px / src.x, 1.0f - py / src.y };
                sheet->hasPivot = true;
            }
            break;
        }

    if (sheet->frames.empty()) {
        err = "the sheet has no frames";
        return nullptr;
    }
    return sheet;
}

std::shared_ptr<SpriteSheetData> SpriteSheetData::Grid(const std::string& image, glm::ivec2 imageSize, int columns, int rows, float frameSeconds)
{
    auto sheet = std::make_shared<SpriteSheetData>();
    sheet->image = image;
    sheet->imageSize = imageSize;
    columns = std::max(columns, 1);
    rows = std::max(rows, 1);
    const int w = imageSize.x / columns, h = imageSize.y / rows;
    for (int r = 0; r < rows; ++r)
        for (int c = 0; c < columns; ++c) {
            SpriteFrame f;
            f.rect = { c * w, r * h, w, h };
            f.sourceSize = { w, h };
            f.duration = frameSeconds;
            f.name = std::to_string(r * columns + c);
            sheet->frames.push_back(f);
        }
    return sheet;
}
}
