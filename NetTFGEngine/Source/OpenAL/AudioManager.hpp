#ifndef AUDIO_MANAGER_HPP
#define AUDIO_MANAGER_HPP

#include "AudioSystem.hpp"
#include "AudioOutput.hpp"
#include "ecs/ecs.hpp"
#include "Utils/Debug/Debug.hpp"
#include "Utils/UserDataPath.hpp"

#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <fstream>
#include <algorithm>

const int AUDIO_TICKS_PER_SECOND = 60;
// Nanoseconds, not ms: 1000 / 60 truncates to 16 ms, which would really tick at 62.5 Hz.
const std::chrono::nanoseconds AUDIO_TICK_DURATION(1000000000LL / AUDIO_TICKS_PER_SECOND);

class AudioManager {
private:
    AudioManager() = default;
    ~AudioManager() = default;
    AudioManager(const AudioManager&) = delete;
    AudioManager& operator=(const AudioManager&) = delete;

    static AudioSystem* audioSystem;
    // The world whose sounds play (its renderer's EntityManager). Only compared, never dereferenced, off the render
    // thread: the audio thread works from the snapshots that world's render frames publish.
    static std::atomic<EntityManager*> entityManager;
    static std::mutex            audioMutex;

    // Render -> audio mailbox (small lock, held for a swap): the latest frame's snapshot, play requests of frames the
    // audio thread hasn't seen yet folded in. Audio -> render: entities to destroy.
    static std::mutex            snapshotMutex;
    static AudioFrameSnapshot    pendingSnapshot;
    static bool                  pendingFresh;
    static std::vector<std::pair<const void*, Entity>> destroyRequests;
    static std::thread           audioThread;
    static std::atomic<bool>     threadRunning;

	static std::string currentMusicFile;

    // Audio thread only: the snapshot the last tick ran on.
    static AudioFrameSnapshot    lastSnapshot;

public:
    static void Start() {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (!threadRunning) {
            threadRunning = true;
            audioThread = std::thread([]() {
                Debug::SetThreadName("Audio");
                audioSystem = new AudioSystem();
                LoadAudioSettings();
                Debug::Info("AudioManager") << "Audio system initialized on dedicated thread\n";
                audioLoop();
                delete audioSystem;
                audioSystem = nullptr;
                });
        }
    }

    static void Stop() {
        {
            std::lock_guard<std::mutex> lock(audioMutex);
            threadRunning = false;
        }
        if (audioThread.joinable()) {
            audioThread.join();
        }
    }

    static void SetEntityManager(EntityManager* em) {
        entityManager = em;
    }

    // Render thread, end of a frame of the world `em`, WITH its EntityManager mutex held (IECSGameRenderer::Render):
    // hands the audio thread this frame's listener and sources, and destroys what the audio thread asked to. Play
    // requests are consumed here (the component's `play` goes back to false), so each sounds once.
    static void PublishFrame(EntityManager& em) {
        if (entityManager.load() != &em) return;   // not the world that is playing

        AudioFrameSnapshot snap;
        snap.owner = &em;
        {
            auto listenerQuery = em.CreateQuery<AudioListenerComponent, Transform>();
            for (auto [ent, listener, t] : listenerQuery) {
                snap.hasListener = true;
                snap.listenerPos = t->getPosition();
                snap.listenerRot = t->getRotation();
                break;
            }
        }
        {
            auto sourceQuery = em.CreateQuery<AudioSourceComponent, Transform>();
            for (auto [ent, audio, t] : sourceQuery) {
                snap.sources.push_back({ ent, *audio, t->getPosition() });
                audio->play = false;
            }
        }

        std::vector<std::pair<const void*, Entity>> toDestroy;
        {
            std::lock_guard<std::mutex> lock(snapshotMutex);
            if (pendingFresh && pendingSnapshot.owner == snap.owner) {
                // The audio thread hasn't taken the previous one: keep its play requests.
                std::unordered_map<Entity, bool> pendingPlay;
                for (const auto& s : pendingSnapshot.sources)
                    if (s.desc.play) pendingPlay[s.entity] = true;
                if (!pendingPlay.empty())
                    for (auto& s : snap.sources)
                        if (pendingPlay.count(s.entity)) s.desc.play = true;
            }
            pendingSnapshot = std::move(snap);
            pendingFresh = true;
            toDestroy.swap(destroyRequests);
        }

        for (const auto& [owner, ent] : toDestroy) {
            if (owner != &em || !em.IsEntityValid(ent)) continue;
            if (!em.GetComponent<AudioSourceComponent>(ent)) continue;   // id reused by something else
            em.DestroyEntity(ent);
        }
    }

    // Call BEFORE CloseClient()/unloadBin(): releases every AL source held by the closing client's entities so they don't leak into the pool or keep playing as ghost audio.
    // The sources live in the audio thread's mirror, not in the components, so the closing world's EntityManager isn't
    // touched (no lock on it either).
    static void FlushEntities(EntityManager* em) {
        if (!em) return;

        std::lock_guard<std::mutex> lock(audioMutex);

        // Stop publishing for it, and drop what it already published.
        EntityManager* expected = em;
        entityManager.compare_exchange_strong(expected, nullptr);
        {
            std::lock_guard<std::mutex> slock(snapshotMutex);
            if (pendingSnapshot.owner == em) {
                pendingSnapshot = AudioFrameSnapshot{};
                pendingFresh = false;
            }
            destroyRequests.erase(std::remove_if(destroyRequests.begin(), destroyRequests.end(),
                [em](const std::pair<const void*, Entity>& r) { return r.first == em; }), destroyRequests.end());
        }

        if (!audioSystem) return;
        audioSystem->FlushOwner(em);
        lastSnapshot = AudioFrameSnapshot{};

        Debug::Info("AudioManager") << "Flushed audio entities for closing client\n";
    }

    // Authoritative client-switch cleanup: operates directly on the AL source pool instead of the ECS, since FlushEntities alone can't reach entities when the EntityManager pointer isn't valid (e.g. OnlineClient moves gameLogic_ before teardown).
    // Call after FlushEntities(closing EM): entityManager is then either null or the scene being switched to, whose live
    // sources are kept. Lock order audioMutex -> EntityManager mutex, same as audioLoop().
    static void StopAllSources() {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (audioSystem) audioSystem->StopAllSources(entityManager.load());
    }

    static void PlayMusic(const std::string& file, bool loop = true) {
        std::lock_guard<std::mutex> lock(audioMutex);

		if (currentMusicFile == file) return; // Avoid restarting the same music file

        if (audioSystem) audioSystem->PlayMusic(file, loop);
		currentMusicFile = file;
    }

    static void StopMusic() {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (audioSystem) audioSystem->StopMusic();
		currentMusicFile.clear();
    }

    static void SetMusicVolume(float volume) {
        std::lock_guard<std::mutex> lock(audioMutex);
        if (audioSystem) audioSystem->SetMusicVolume(volume);
    }

    // Deliberately NOT behind audioMutex: the audio thread takes audioMutex before the EntityManager mutex, while a settings
    // slider calls this from the render thread holding that EntityManager mutex. That lock inversion used to deadlock as
    // soon as the sound tab opened; AudioChannelManager is lock-free for this reason (see AudioChannels.hpp).
    static void SetChannelVolume(AudioChannel channel, float volume) {
        AudioChannelManager::instance().SetVolume(channel, volume);
    }

    // Raw, unscaled channel volume (not multiplied by master) — what the
    // settings UI should read, so the master slider doesn't visually move
    // every other slider when dragged.
    static float GetChannelVolume(AudioChannel channel) {
        return AudioChannelManager::instance().GetVolumeRaw(channel);
    }

    // Speakers / headphones / surround. Lock-free like SetChannelVolume (same lock-order reason): the audio thread picks
    // the change up on its next tick and resets the device in place (AudioSystem::applyOutputMode).
    static void SetOutputMode(AudioOutputMode mode) {
        AudioOutputSettings::instance().SetMode(mode);
    }

    static AudioOutputMode GetOutputMode() {
        return AudioOutputSettings::instance().GetMode();
    }

    // PERSISTENCE: audio_settings.cfg holds the five channel volumes and the output mode. Saved
    // from the settings menu's footer alongside RenderSettings; loaded once,
    // right after the audio thread creates its AudioSystem (Start() above).
    static bool SaveAudioSettings() {
        std::ofstream f(UserDataPath::File("audio_settings.cfg"));
        if (!f.is_open()) return false;

        f << "master " << GetChannelVolume(AudioChannel::MASTER) << "\n";
        f << "music "  << GetChannelVolume(AudioChannel::MUSIC)  << "\n";
        f << "sfx "    << GetChannelVolume(AudioChannel::SFX)    << "\n";
        f << "voice "  << GetChannelVolume(AudioChannel::VOICE)  << "\n";
        f << "ui "     << GetChannelVolume(AudioChannel::UI)     << "\n";
        f << "output " << static_cast<int>(GetOutputMode())    << "\n";

        return f.good();
    }

    static bool LoadAudioSettings() {
        std::ifstream f(UserDataPath::File("audio_settings.cfg"));
        if (!f.is_open()) return false;

        std::string key;
        float value = 0.0f;
        bool applied = false;

        while (f >> key >> value) {
            if (key == "output") {
                SetOutputMode(static_cast<AudioOutputMode>(static_cast<int>(value)));   // SetMode clamps it
                applied = true;
                continue;
            }

            value = std::clamp(value, 0.0f, 1.0f);

            if (key == "master")      SetChannelVolume(AudioChannel::MASTER, value);
            else if (key == "music")  SetChannelVolume(AudioChannel::MUSIC, value);
            else if (key == "sfx")    SetChannelVolume(AudioChannel::SFX, value);
            else if (key == "voice")  SetChannelVolume(AudioChannel::VOICE, value);
            else if (key == "ui")     SetChannelVolume(AudioChannel::UI, value);
            else continue;

            applied = true;
        }

        return applied;
    }

private:
    static void audioLoop() {
        auto nextTick = std::chrono::high_resolution_clock::now();
        auto lastTick = std::chrono::high_resolution_clock::now();

        int tickCount = 0;
        std::vector<long long> tickDurations;
        const size_t MAX_SAMPLES = 30;
        auto sampleStart = std::chrono::high_resolution_clock::now();

        while (threadRunning) {
            auto now = std::chrono::high_resolution_clock::now();
            float dt = std::chrono::duration<float>(now - lastTick).count();
            lastTick = now;

            // Under audioMutex, so FlushEntities can't tear the world's sources down mid-tick (ghost audio). No ECS lock:
            // the tick runs on the newest snapshot the render thread published (or the last one again, positions
            // unchanged, when no frame came in since).
            {
                std::lock_guard<std::mutex> lock(audioMutex);
                // Music doesn't depend on any world: its stream is refilled every tick.
                if (audioSystem) audioSystem->UpdateMusic();
                {
                    std::lock_guard<std::mutex> slock(snapshotMutex);
                    if (pendingFresh) {
                        lastSnapshot = std::move(pendingSnapshot);
                        pendingSnapshot = AudioFrameSnapshot{};
                        pendingFresh = false;
                    }
                }

                if (audioSystem && lastSnapshot.owner && lastSnapshot.owner == entityManager.load()) {
                    std::vector<Entity> destroy;
                    audioSystem->Update(lastSnapshot, dt, destroy);
                    // Taken: a reused snapshot must not play them again.
                    for (auto& s : lastSnapshot.sources) s.desc.play = false;
                    if (!destroy.empty()) {
                        std::lock_guard<std::mutex> slock(snapshotMutex);
                        for (Entity e : destroy) destroyRequests.emplace_back(lastSnapshot.owner, e);
                    }
                }
            }

            tickCount++;
            if (tickCount == AUDIO_TICKS_PER_SECOND) {
                auto tickEnd = std::chrono::high_resolution_clock::now();
                auto duration = tickEnd - sampleStart;
                sampleStart = tickEnd;

                auto durationUs = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
                tickDurations.push_back(durationUs);
                if (tickDurations.size() > MAX_SAMPLES)
                    tickDurations.erase(tickDurations.begin());

                long long sum = 0;
                for (auto d : tickDurations) sum += d;
                double mean = static_cast<double>(sum) / tickDurations.size();

                double currentMs = (durationUs / 1000.0) / AUDIO_TICKS_PER_SECOND;
                double meanMs = (mean / 1000.0) / AUDIO_TICKS_PER_SECOND;

                tickCount = 0;
            }

            nextTick += AUDIO_TICK_DURATION;
            // Fell behind (debugger break, long device switch): resync instead of running a burst of catch-up ticks.
            const auto afterTick = std::chrono::high_resolution_clock::now();
            if (nextTick < afterTick)
                nextTick = afterTick;
            std::this_thread::sleep_until(nextTick);
        }

        Debug::Info("AudioManager") << "Audio thread shutting down\n";
    }
};

AudioSystem* AudioManager::audioSystem = nullptr;
std::atomic<EntityManager*> AudioManager::entityManager{ nullptr };
std::mutex        AudioManager::snapshotMutex;
AudioFrameSnapshot AudioManager::pendingSnapshot;
bool              AudioManager::pendingFresh = false;
std::vector<std::pair<const void*, Entity>> AudioManager::destroyRequests;
AudioFrameSnapshot AudioManager::lastSnapshot;
std::mutex        AudioManager::audioMutex;
std::thread       AudioManager::audioThread;
std::atomic<bool> AudioManager::threadRunning{ false };
std::string AudioManager::currentMusicFile = "";

#endif // AUDIO_MANAGER_HPP