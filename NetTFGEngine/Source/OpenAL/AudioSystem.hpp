#ifndef AUDIO_SYSTEM_HPP
#define AUDIO_SYSTEM_HPP

#ifdef NETTFG_HEADLESS
#error "OpenAL/AudioSystem.hpp is client-only (OpenGL/GLFW/OpenAL/FreeType/SOIL): headless targets (NetTFGEngineCore, GameServer) must not include it"
#endif

#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include "AudioComponents.hpp"
#include "AudioChannels.hpp"
#include "AudioOutput.hpp"

#include "Utils/Debug/Debug.hpp"
#include "Utils/AssetManager.hpp"

#include <AL/alc.h>
#include <AL/al.h>
#include <AL/alext.h>
#include <cstdint>
#include <type_traits>

// AudioSourceComponent stores the AL handles as plain integers (see AudioComponents.hpp) and passes their addresses to alGen*/alGet*.
static_assert(std::is_same_v<ALuint, uint32_t> && std::is_same_v<ALint, int32_t>, "AudioSourceComponent handle types must match OpenAL's");

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <array>
#include <vector>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <unordered_map>
#include <string>

#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"

// Declarations only: the implementation is compiled in OpenAL/StbVorbis.cpp, on its own (it defines macros such as
// C, L, R and malloc that must not leak into anything else).
#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"
#undef STB_VORBIS_HEADER_ONLY

// What the audio thread needs from one render frame: the listener and every AudioSourceComponent with its position.
// Built by the render thread at the end of its frame, while it already holds the world's EntityManager mutex
// (AudioManager::PublishFrame); the audio thread then never touches the ECS (it used to take that mutex every tick and
// wait out whole render frames, 10-30 ms, for it). `owner` is the EntityManager it came from.
struct AudioFrameSnapshot {
    const void* owner = nullptr;
    bool hasListener = false;
    glm::vec3 listenerPos{ 0.0f };
    glm::vec3 listenerRot{ 0.0f };   // degrees, as Transform::getRotation
    struct Source {
        Entity entity;
        AudioSourceComponent desc;   // the game-side fields; `play` = a play request since the last snapshot
        glm::vec3 pos;
    };
    std::vector<Source> sources;
};

// Runs on the audio thread only (AudioManager). Not part of any ECS world: it works from AudioFrameSnapshots.
class AudioSystem {
public:

    AudioSystem() {
        initializeOpenAL();   // opens default device (effective default)
        initMusicSource();
        initSourcePool();
    }

    ~AudioSystem() {
        shutdownOpenAL();
    }

    // Lock-free global singleton (see AudioChannels.hpp) — not owned here,
    // so channel volumes stay valid, and settable, even before this
    // AudioSystem exists or after it's torn down.
    AudioChannelManager& channels = AudioChannelManager::instance();

    // Returns list of available playback devices (OS names exposed to OpenAL)
    std::vector<std::string> GetAvailableDevices() {
        std::vector<std::string> devices;

        // If enumeration extension available, use ALL_DEVICES_SPECIFIER
        if (alcIsExtensionPresent(nullptr, "ALC_ENUMERATION_EXT") == AL_FALSE) {
            // enumeration not supported: return default device string if present
            const ALCchar* def = alcGetString(nullptr, ALC_DEFAULT_DEVICE_SPECIFIER);
            if (def) devices.emplace_back(reinterpret_cast<const char*>(def));
            return devices;
        }

        const ALCchar* deviceList = alcGetString(nullptr, ALC_ALL_DEVICES_SPECIFIER);
        if (!deviceList) return devices;

        const ALCchar* ptr = deviceList;
        while (*ptr) {
            devices.emplace_back(std::string(ptr));
            ptr += strlen(ptr) + 1;
        }
        return devices;
    }

    // The name we stored when opening the device (most reliable)
    std::string GetCurrentDevice() {
        if (!currentDeviceName.empty()) return currentDeviceName;

        // fallback: try device specifier (may return "OpenAL Soft")
        if (device) {
            const ALCchar* ds = alcGetString(device, ALC_DEVICE_SPECIFIER);
            if (ds) return std::string(reinterpret_cast<const char*>(ds));
        }
        return std::string();
    }

    // Returns the default device string reported by OpenAL.
    // Note: on some systems/implementations this may be "OpenAL Soft"
    std::string GetDefaultDevice() {
        const ALCchar* defaultDevice = alcGetString(nullptr, ALC_DEFAULT_DEVICE_SPECIFIER);
        return defaultDevice ? std::string(reinterpret_cast<const char*>(defaultDevice)) : std::string();
    }

    // Returns the effective default device name as exposed by enumeration:
    // - If enumeration available, the first string in ALC_ALL_DEVICES_SPECIFIER is typically the OS default.
    // - Fallback to ALC_DEFAULT_DEVICE_SPECIFIER if enumeration not available.
    std::string GetEffectiveDefaultDevice() {
        auto list = GetAvailableDevices();
        if (!list.empty()) return list.front();
        return GetDefaultDevice();
    }

    // Returns true if the system default device (effective) is different from the one we opened.
    bool HasDeviceChanged() {
        std::string current = GetCurrentDevice();
        std::string effectiveDefault = GetEffectiveDefaultDevice();

        if (current.empty() || effectiveDefault.empty()) return false;
        return current != effectiveDefault;
    }

    // Switch to whatever OpenAL considers the effective default device (via enumeration fallback).
    bool SwitchToDefaultDevice() {
        std::string defaultDevice = GetEffectiveDefaultDevice();
        if (defaultDevice.empty()) {
            Debug::Warning("AudioSystem") << "No effective default device available to switch to.\n";
            return false;
        }
        return ChangeOutputDevice(defaultDevice);
    }

    // Change to a device by name. If open fails, attempts to open NULL (implementation default).
    // Looping source offsets are saved (from the mirror) BEFORE shutdownOpenAL is called: after it they'd always be 0.
    bool ChangeOutputDevice(const std::string& deviceName) {

        // Use musicPlaying instead of AL source state: a device unplug can silently stop the source before we get here.
        bool wasMusicPlaying = musicPlaying && !lastMusicFile.empty();

        // Save current music file/loop so we can restart after switching.
        std::string savedMusicFile = lastMusicFile;
        bool savedMusicLoop = lastMusicLoop;
        float savedMusicVolume = musicVolume;

        // Save music playback position so we can resume mid-track after the swap.
        // AL_SAMPLE_OFFSET gives the exact sample cursor; works even if the
        // source was stopped by the device disconnect.
        ALint savedMusicOffset = 0;
        if (musicSource && !savedMusicFile.empty()) {
            if (musicVorbis) savedMusicOffset = static_cast<ALint>(StreamPositionFrames());
            else alGetSourcei(musicSource, AL_SAMPLE_OFFSET, &savedMusicOffset);
        }

        // Save looping source offsets before shutdownOpenAL destroys the context.
        for (auto& [ent, m] : mirror) {
            AudioSourceComponent& audio = m.ac;
            if (audio.initialized) {
                if (audio.loop) {
                    alGetSourcei(audio.source, AL_SAMPLE_OFFSET, &audio.savedSampleOffset);
                }
                else {
                    audio.savedSampleOffset = 0;
                }
                // Mark uninitialized now. We do NOT call cleanupSource here because
                // shutdownOpenAL is about to destroy the entire context — calling
                // alDeleteSources on a dying context causes errors and is unnecessary.
                audio.initialized = false;
                audio.source = 0;
                audio.buffer = 0;
            }
        }

        // Shutdown current device (music state + entity source state already saved above).
        shutdownOpenAL();

        // Try to open requested device.
        ALCdevice* newDevice = alcOpenDevice(deviceName.c_str());
        if (!newDevice) {
            Debug::Warning("AudioSystem") << "Failed to open requested device '" << deviceName << "'. Trying implementation default (nullptr).\n";
            newDevice = alcOpenDevice(nullptr);
            if (!newDevice) {
                Debug::Error("AudioSystem") << "Failed to open any device while switching.\n";
                return false;
            }
            else {
                Debug::Warning("AudioSystem") << "Opened implementation default device instead.\n";
            }
        }

        // Create context with the output mode from the settings (headphones HRTF, speakers...).
        const AudioOutputMode outputMode = AudioOutputSettings::instance().GetMode();
        const auto attrs = ContextAttribs(outputMode);
        ALCcontext* newContext = alcCreateContext(newDevice, attrs.data());
        if (!newContext) {
            Debug::Warning("AudioSystem") << "Context creation with output-mode attributes failed on new device, falling back to normal context.\n";
            newContext = alcCreateContext(newDevice, nullptr);
            if (!newContext) {
                Debug::Error("AudioSystem") << "Failed to create context on new device\n";
                alcCloseDevice(newDevice);
                return false;
            }
        }

        if (!alcMakeContextCurrent(newContext)) {
            Debug::Error("AudioSystem") << "Failed to make new context current\n";
            alcDestroyContext(newContext);
            alcCloseDevice(newDevice);
            return false;
        }

        // Assign to members (device/context were cleaned in shutdownOpenAL()).
        device = newDevice;
        context = newContext;

        // New context, same reasoning as initializeOpenAL() — see there.
        alDistanceModel(AL_LINEAR_DISTANCE_CLAMPED);

        currentDeviceName = deviceName;
        appliedOutputMode = outputMode;
        logOutputState();

        musicVolume = savedMusicVolume; // restore BEFORE initMusicSource so AL_GAIN is correct
        initMusicSource();
        initSourcePool();

        // The mirror kept every source's record (now uninitialized, loops with their offset): Update re-initializes them
        // on the new device.

        needsReinit = true;

        // Restore music to the new device.
        // We restore lastMusicFile before calling PlayMusic so that shutdownOpenAL's
        // guard (if !lastMusicFile.empty()) stays consistent on any future swap.
        if (!savedMusicFile.empty()) {
            lastMusicFile = savedMusicFile; // pre-restore so shutdownOpenAL guard is correct
            // Back to where we were before the swap so music resumes mid-track.
            PlayMusic(savedMusicFile, savedMusicLoop, savedMusicOffset);
            // If music was not playing before the swap, stop it again after reload.
            if (!wasMusicPlaying) {
                alSourceStop(musicSource);
            }
        }

        Debug::Info("AudioSystem") << "Device switched successfully to: " << currentDeviceName << "\n";
        return true;
    }

    // OGG Vorbis files stream (a few small buffers refilled by UpdateMusic); anything else is decoded whole into one
    // buffer, as WAV music always was. startFrame: where to resume (a device swap).
    void PlayMusic(const std::string& file, bool loop = true, int64_t startFrame = 0)
    {
        if (IsStreamedMusic(file)) {
            // Leaving a whole-buffer track: give its buffer back.
            if (musicBuffer != 0) {
                alSourceStop(musicSource);
                alSourcei(musicSource, AL_BUFFER, 0);
                AssetManager::instance().unloadAsset<MusicBuffer>(lastMusicFile);
                musicBuffer = 0;
            }
            StopMusic();
            if (StartMusicStream(file, loop, startFrame)) {
                lastMusicFile = file;
                lastMusicLoop = loop;
                musicPlaying = true;
                Debug::Info("AudioSystem") << "Music streaming: " << file << "\n";
            }
            return;
        }
        // Leaving a stream for a whole-buffer track.
        StopMusicStream();
        alSourcei(musicSource, AL_LOOPING, loop ? AL_TRUE : AL_FALSE);

        // Step 1: Acquire new buffer FIRST
        auto reqBuffer =
            AssetManager::instance().loadAsset<MusicBuffer>(file);

        if (!reqBuffer)
        {
            Debug::Error("AudioSystem")
                << "Failed to load music WAV: " << file << "\n";
            return;
        }

        ALuint newBuffer = reqBuffer->value;

        // Clear any pending AL error before binding: a stale error from a device swap would wrongly trigger the rollback branch below.
        alGetError();

        // Step 2: Try to bind & configure
        alSourceStop(musicSource);
        alSourcei(musicSource, AL_BUFFER, newBuffer);
        alSourcei(musicSource, AL_LOOPING, loop ? AL_TRUE : AL_FALSE);
        alSourcef(musicSource, AL_GAIN, MusicGain());

        if (alGetError() != AL_NO_ERROR)
        {
            // Rollback
            alSourcei(musicSource, AL_BUFFER, musicBuffer);
            AssetManager::instance().unloadAsset<MusicBuffer>(file);

            Debug::Error("AudioSystem")
                << "Failed to bind music source: " << file << "\n";
            return;
        }

        // Step 3: Commit (safe point)
        if (musicBuffer != 0)
        {
            AssetManager::instance().unloadAsset<MusicBuffer>(lastMusicFile);
        }

        musicBuffer = newBuffer;
        lastMusicFile = file;
        lastMusicLoop = loop;
        musicPlaying = true; // track playing state independently of AL source state

        if (startFrame > 0) alSourcei(musicSource, AL_SAMPLE_OFFSET, static_cast<ALint>(startFrame));
        alSourcePlay(musicSource);

        Debug::Info("AudioSystem")
            << "Music playing: " << file << "\n";
    }


    void StopMusic() {
        StopMusicStream();
        if (musicSource) alSourceStop(musicSource);
        musicPlaying = false;
        // FIX: also zero musicBuffer so shutdownOpenAL's guard (if !lastMusicFile.empty())
        // and PlayMusic's old-buffer guard (if musicBuffer != 0) stay consistent.
        lastMusicFile.clear();
        musicBuffer = 0;
    }

    // Base mix level for the current track, set by game code (e.g. "play this
    // music at 25%"); independent of the user's Music/Master channel sliders.
    void SetMusicVolume(float volume) {
        musicVolume = glm::clamp(volume, 0.0f, 1.0f);
        if (musicSource) alSourcef(musicSource, AL_GAIN, MusicGain());
    }

    // Final music gain: base track level * the user's Music channel volume
    // (which already folds in Master via AudioChannelManager::GetVolume).
    float MusicGain() {
        return musicVolume * channels.GetVolume(AudioChannel::MUSIC);
    }

    // One audio tick from the latest render frame's snapshot. Entities to destroy (finished fire-and-forget one-shots,
    // pendingToDestroy) are appended to destroyOut; the render thread destroys them (AudioManager::PublishFrame).
    void Update(const AudioFrameSnapshot& snap, float deltaTime, std::vector<Entity>& destroyOut)
    {
        // 0. CHECK FOR DEVICE CHANGES. Throttled: listing the devices makes OpenAL Soft probe every endpoint, too costly
        // to do on every 60 Hz tick, and a plug/unplug noticed half a second later is fine.
        deviceCheckTimer -= deltaTime;
        if (deviceCheckTimer <= 0.0f) {
            deviceCheckTimer = DEVICE_CHECK_INTERVAL;
            if (HasDeviceChanged()) {
                Debug::Info("AudioSystem") << "Default audio device changed (effective). Switching to it.\n";
                SwitchToDefaultDevice();
            }
        }

        // 0b. OUTPUT MODE CHANGED IN THE SETTINGS (speakers/headphones...): reset the device in place.
        applyOutputMode();

        // 1. REINITIALIZE AFTER DEVICE CHANGE (offsets restored by ChangeOutputDevice; section 4 re-initializes each source)
        if (needsReinit) {
            needsReinit = false;
        }

        // 1b. Re-apply music gain every tick so a Music/Master slider drag
        // updates the currently playing track immediately, not just on the
        // next PlayMusic() call.
        if (musicSource) {
            alSourcef(musicSource, AL_GAIN, MusicGain());
        }

        // Another world's snapshot (scene switch): the previous world's sources go.
        if (snap.owner != mirrorOwner) {
            FlushOwner(mirrorOwner);
            mirrorOwner = snap.owner;
        }

        // 2. CLEANUP ENTITIES GONE FROM THE WORLD (not in this snapshot)
        ++mirrorEpoch;
        for (const AudioFrameSnapshot::Source& src : snap.sources) {
            auto it = mirror.find(src.entity);
            if (it != mirror.end() && it->second.ac.filePath != src.desc.filePath) {
                // The id was reused by another sound since the last snapshot.
                cleanupSource(it->second.ac);
                mirror.erase(it);
                it = mirror.end();
            }
            if (it == mirror.end()) {
                MirrorSource m;
                m.ac.filePath = src.desc.filePath;
                it = mirror.emplace(src.entity, std::move(m)).first;
            }
            MirrorSource& m = it->second;
            m.epoch = mirrorEpoch;
            m.pos = src.pos;
            // Game-side fields from the snapshot; the AL handles and the saved offset stay the mirror's own.
            m.ac.loop = src.desc.loop;
            m.ac.gain = src.desc.gain;
            m.ac.pitch = src.desc.pitch;
            m.ac.referenceDistance = src.desc.referenceDistance;
            m.ac.maxDistance = src.desc.maxDistance;
            m.ac.rolloffFactor = src.desc.rolloffFactor;
            m.ac.channel = src.desc.channel;
            m.ac.destroyOnFinish = src.desc.destroyOnFinish;
            m.ac.pendingToDestroy = src.desc.pendingToDestroy;
            m.ac.play = m.ac.play || src.desc.play;   // a request waits until a source is free
        }
        for (auto it = mirror.begin(); it != mirror.end(); ) {
            if (it->second.epoch != mirrorEpoch) {
                cleanupSource(it->second.ac);
                it = mirror.erase(it);
            }
            else {
                ++it;
            }
        }

        // 3. LISTENER UPDATE
        if (snap.hasListener) {
            Transform listenerT{};
            listenerT.setPosition(snap.listenerPos);
            listenerT.setRotation(snap.listenerRot);
            setListenerFromTransform(listenerT);
        }

        // 4. 3D SOURCES
        for (auto it = mirror.begin(); it != mirror.end(); ) {
            const Entity ent = it->first;
            AudioSourceComponent* audio = &it->second.ac;

            if (audio->initialized) {
                ALint state;
                alGetSourcei(audio->source, AL_SOURCE_STATE, &state);

                // AUTO-CLEANUP FINISHED ONE-SHOTS
                if (state == AL_STOPPED && !audio->loop) {
                    cleanupSource(*audio);
                    if (audio->destroyOnFinish || audio->pendingToDestroy) {
                        destroyOut.push_back(ent);
                        it = mirror.erase(it);
                        continue;
                    }
                    ++it;
                    continue;
                }
            }

            // Only when there is something to sound: a loop, a pending play, or a loop resuming after a device swap. A
            // finished one-shot (play already consumed) whose entity is still around stays released instead of taking a
            // source and re-decoding its WAV every tick for nothing.
            const bool wantsSource = audio->play || audio->loop || audio->savedSampleOffset > 0;
            if (!audio->initialized && wantsSource) {
                initializeSource(*audio);

                // After a device swap, looping sources resume from their saved position.
                // savedSampleOffset is 0 for one-shots (they wait for audio->play as normal).
                if (audio->initialized && audio->loop && audio->savedSampleOffset > 0) {
                    // Set AL_SAMPLE_OFFSET before alSourcePlay, or the seek is lost.
                    alSourcei(audio->source, AL_SAMPLE_OFFSET, audio->savedSampleOffset);
                    alSourcePlay(audio->source);
                    audio->savedSampleOffset = 0;
                }
            }

            // Init failed (no free source, bad WAV): source is 0 and every AL call below would raise AL_INVALID_NAME, a
            // sticky error that made the next WAV load fail too (a self-sustaining cascade). Skip it and retry next tick;
            // `play` stays set so a one-shot still sounds once a source frees up.
            if (!audio->initialized) {
                if (audio->pendingToDestroy) {
                    destroyOut.push_back(ent);
                    it = mirror.erase(it);
                    continue;
                }
                ++it;
                continue;
            }

            updateSourceTransform(*audio, it->second.pos);

            // Attenuation from the component every tick (pool sources are shared, and the game may tune them live).
            alSourcef(audio->source, AL_REFERENCE_DISTANCE, audio->referenceDistance);
            alSourcef(audio->source, AL_MAX_DISTANCE, std::max(audio->maxDistance, audio->referenceDistance));
            alSourcef(audio->source, AL_ROLLOFF_FACTOR, audio->rolloffFactor);

            float finalGain = audio->gain * channels.GetVolume(audio->channel);
            alSourcef(audio->source, AL_GAIN, finalGain);
            alSourcef(audio->source, AL_PITCH, audio->pitch);

            // alSourcePlay on a playing source restarts it from the top. A loop that the game keeps flagging `play` (to
            // make sure it runs) only ever sounded its first tick's worth of samples, with a click at every restart.
            if (audio->play) {
                ALint state;
                alGetSourcei(audio->source, AL_SOURCE_STATE, &state);
                if (!(audio->loop && state == AL_PLAYING))
                    alSourcePlay(audio->source);
                audio->play = false;
            }

            if (audio->pendingToDestroy)
            {
                cleanupSource(*audio);
                destroyOut.push_back(ent);
                it = mirror.erase(it);
                continue;
            }
            ++it;
        }
    }

    // Releases every source of `owner`'s world (scene closing). Null owner: nothing.
    void FlushOwner(const void* owner)
    {
        if (!owner || owner != mirrorOwner) return;
        for (auto& [ent, m] : mirror) cleanupSource(m.ac);
        mirror.clear();
        mirrorOwner = nullptr;
    }

    const void* MirrorOwner() const { return mirrorOwner; }

    // Every audio tick, with or without a world: refills the music stream's buffers as they finish playing.
    void UpdateMusic()
    {
        if (!musicVorbis || !musicSource) return;

        ALint processed = 0;
        alGetSourcei(musicSource, AL_BUFFERS_PROCESSED, &processed);
        while (processed-- > 0) {
            ALuint buf = 0;
            alSourceUnqueueBuffers(musicSource, 1, &buf);
            ALint bytes = 0;
            alGetBufferi(buf, AL_SIZE, &bytes);
            streamFramesDone += bytes / (2 * std::max(streamChannels, 1));
            if (FillStreamBuffer(buf))
                alSourceQueueBuffers(musicSource, 1, &buf);
        }

        // Ran dry (the thread stalled longer than the queue lasts) while there is still music: start it again.
        ALint state = 0, queued = 0;
        alGetSourcei(musicSource, AL_SOURCE_STATE, &state);
        alGetSourcei(musicSource, AL_BUFFERS_QUEUED, &queued);
        if (musicPlaying && state != AL_PLAYING && queued > 0)
            alSourcePlay(musicSource);
    }

    // SOURCE LIFECYCLE (public so AudioManager can call them directly when
    // flushing a client's entities on shutdown)

    // Allocates an AL source from the pool, loads the WAV buffer via
    // AssetManager, and marks the component as initialized.
    void initializeSource(AudioSourceComponent& ac)
    {
        if (ac.initialized)
            return;

        // Source first: with the pool exhausted, loading the buffer first decoded the whole WAV only to unload it again,
        // on every tick, for every waiting component.
        const ALuint source = acquireSource();
        if (source == 0)
        {
            Debug::Warning("AudioSystem")
                << "No free audio sources available\n";
            return;
        }

        auto reqBuffer =
            AssetManager::instance().loadAsset<AudioBuffer>(ac.filePath);

        if (!reqBuffer)
        {
            releaseSource(source);
            Debug::Error("AudioSystem")
                << "Failed to load WAV: " << ac.filePath << "\n";
            return;
        }

        ac.source = source;
        ac.buffer = reqBuffer->value;

        alSourcei(ac.source, AL_BUFFER, ac.buffer);
        alSourcei(ac.source, AL_LOOPING, ac.loop ? AL_TRUE : AL_FALSE);
        // Distance attenuation is applied from the component in Update(), before the source first plays.

        ac.initialized = true;
    }

    // Stops the AL source, returns it to the pool, releases the buffer
    // ref-count in AssetManager, and resets the component fields to zero.
    void cleanupSource(AudioSourceComponent& ac)
    {
        if (!ac.initialized)
            return;

        releaseSource(ac.source);

        AssetManager::instance().unloadAsset<AudioBuffer>(ac.filePath);

        ac.initialized = false;
        ac.source = 0;
        ac.buffer = 0;
    }


    // Updates the AL source position from the entity's Transform.
    // Engine is Z-up right-handed; OpenAL is Y-up right-handed.
    // Remap: OpenAL(x, y, z) = Engine(x, z, -y)
    void updateSourceTransform(AudioSourceComponent& ac, const glm::vec3& newPos)
    {
        if (!ac.initialized) return;

        auto toAL = [](glm::vec3 v) -> glm::vec3 {
            return { v.x, v.z, -v.y };
            };

        glm::vec3 posAL = toAL(newPos);
        alSource3f(ac.source, AL_POSITION, posAL.x, posAL.y, posAL.z);
    }

    // Stops every SFX source directly via the pool (ECS may be unreachable on deactivation); buffer ref-counts are released later by unloadBin, and music is left untouched.
    // `keep`: the EntityManager of a client that stays live (the scene being switched TO), or null. Its initialized
    // sources are left alone: this runs after the new client is already active, and wiping them left its components
    // marked initialized on sources the pool had handed back out (shared sources, double releases, buffer ref-counts off).
    void StopAllSources(const void* keep = nullptr)
    {
        std::unordered_set<ALuint> keptSources;

        if (keep && keep == mirrorOwner) {
            for (auto& [ent, m] : mirror)
                if (m.ac.initialized && m.ac.source != 0)
                    keptSources.insert(m.ac.source);
        }
        else {
            // Not the live world's: its records point at sources about to be stopped.
            mirror.clear();
            mirrorOwner = nullptr;
        }

        for (size_t i = 0; i < sourcePool.size(); ++i)
        {
            if (keptSources.count(sourcePool[i])) {
                sourceInUse[i] = true;
                continue;
            }

            // Stop every other source that is still audible, whether the pool slot
            // is marked in-use or not (guards against any leaked acquisitions).
            ALint state;
            alGetSourcei(sourcePool[i], AL_SOURCE_STATE, &state);
            if (sourceInUse[i] || state == AL_PLAYING || state == AL_PAUSED)
            {
                alSourceStop(sourcePool[i]);
                alSourcei(sourcePool[i], AL_BUFFER, 0);
                sourceInUse[i] = false;
            }
        }

        Debug::Info("AudioSystem") << "SFX sources stopped and pool reset (kept " << keptSources.size() << " live)\n";
    }

private:

    // OPENAL CONTEXT
    ALCdevice* device = nullptr;
    ALCcontext* context = nullptr;

    // Track opened device name (most reliable way to know what we opened)
    std::string currentDeviceName;

    // The audio thread's own copy of the current world's sources (snapshot fields + the AL handles), by entity.
    struct MirrorSource { AudioSourceComponent ac; glm::vec3 pos{ 0.0f }; uint64_t epoch = 0; };
    std::unordered_map<Entity, MirrorSource> mirror;
    const void* mirrorOwner = nullptr;   // the EntityManager those entities belong to
    uint64_t mirrorEpoch = 0;
    bool needsReinit = false;

    // music state for restart
    std::string lastMusicFile;
    bool lastMusicLoop = true;

    static constexpr float DEVICE_CHECK_INTERVAL = 0.5f;   // seconds
    float deviceCheckTimer = 0.0f;

    // Output mode the current device/context was opened or last reset with.
    AudioOutputMode appliedOutputMode = AudioOutputMode::Auto;

    // Device attributes for an output mode, zero-terminated. ALC_OUTPUT_MODE_SOFT picks the channel layout / stereo
    // renderer; ALC_HRTF_SOFT is passed alongside for OpenAL Soft builds older than ALC_SOFT_output_mode.
    // Implementations that know neither just ignore them.
    static std::array<ALCint, 5> ContextAttribs(AudioOutputMode mode) {
        ALCint hrtf = ALC_DONT_CARE_SOFT;
        ALCint output = ALC_ANY_SOFT;
        switch (mode) {
        case AudioOutputMode::Headphones: hrtf = ALC_TRUE;  output = ALC_STEREO_HRTF_SOFT;  break;
        case AudioOutputMode::Stereo:     hrtf = ALC_FALSE; output = ALC_STEREO_BASIC_SOFT; break;
        case AudioOutputMode::Surround51: hrtf = ALC_FALSE; output = ALC_SURROUND_5_1_SOFT; break;
        case AudioOutputMode::Surround71: hrtf = ALC_FALSE; output = ALC_SURROUND_7_1_SOFT; break;
        default: break;   // Auto
        }
        return { ALC_HRTF_SOFT, hrtf, ALC_OUTPUT_MODE_SOFT, output, 0 };
    }

    // Applies a changed AudioOutputSettings mode with alcResetDeviceSOFT, which keeps the context, sources and buffers
    // (and whatever is playing) alive. Without the extension the change only takes effect on the next device open.
    void applyOutputMode() {
        const AudioOutputMode wanted = AudioOutputSettings::instance().GetMode();
        if (wanted == appliedOutputMode || !device) return;
        appliedOutputMode = wanted;   // also on failure: don't retry every tick

        auto resetDevice = alcIsExtensionPresent(device, "ALC_SOFT_HRTF")
            ? reinterpret_cast<LPALCRESETDEVICESOFT>(alcGetProcAddress(device, "alcResetDeviceSOFT"))
            : nullptr;
        if (!resetDevice) {
            Debug::Warning("AudioSystem") << "alcResetDeviceSOFT not available; output mode applies on the next device open.\n";
            return;
        }

        const auto attrs = ContextAttribs(wanted);
        if (!resetDevice(device, attrs.data())) {
            Debug::Error("AudioSystem") << "alcResetDeviceSOFT failed for output mode " << static_cast<int>(wanted) << "\n";
            return;
        }
        logOutputState();
    }

    // What the device actually ended up with: a requested layout or HRTF can be refused (e.g. 7.1 on a stereo endpoint).
    void logOutputState() {
        if (!device) return;

        ALCint hrtfStatus = -1;
        if (alcIsExtensionPresent(device, "ALC_SOFT_HRTF"))
            alcGetIntegerv(device, ALC_HRTF_STATUS_SOFT, 1, &hrtfStatus);

        ALCint outputMode = 0;
        if (alcIsExtensionPresent(device, "ALC_SOFT_output_mode"))
            alcGetIntegerv(device, ALC_OUTPUT_MODE_SOFT, 1, &outputMode);

        const char* modeName = "unknown";
        switch (outputMode) {
        case ALC_MONO_SOFT:         modeName = "mono"; break;
        case ALC_STEREO_BASIC_SOFT: modeName = "stereo (panning)"; break;
        case ALC_STEREO_UHJ_SOFT:   modeName = "stereo (UHJ)"; break;
        case ALC_STEREO_HRTF_SOFT:  modeName = "stereo (HRTF)"; break;
        case ALC_QUAD_SOFT:         modeName = "quad"; break;
        case ALC_SURROUND_5_1_SOFT: modeName = "5.1"; break;
        case ALC_SURROUND_6_1_SOFT: modeName = "6.1"; break;
        case ALC_SURROUND_7_1_SOFT: modeName = "7.1"; break;
        default: break;
        }

        Debug::Info("AudioSystem") << "Output: " << modeName << ", HRTF status " << hrtfStatus
            << " (requested mode " << static_cast<int>(appliedOutputMode) << ")\n";
    }

    bool initializeOpenAL() {
        // Determine effective default device (first enumerated device if possible)
        std::string effectiveDefault = GetEffectiveDefaultDevice(); // uses enumeration or fallback

        // Try to open chosen device (effectiveDefault may be empty, in which case we pass nullptr)
        const char* toOpen = effectiveDefault.empty() ? nullptr : effectiveDefault.c_str();

        device = alcOpenDevice(toOpen);
        if (!device) {
            Debug::Error("AudioSystem") << "Cannot open audio device (" << (toOpen ? toOpen : "nullptr") << ")\n";
            return false;
        }

        if (toOpen) currentDeviceName = toOpen;
        else {
            // best-effort: try to query what the implementation reports as device specifier
            const ALCchar* ds = alcGetString(device, ALC_DEVICE_SPECIFIER);
            currentDeviceName = ds ? std::string(reinterpret_cast<const char*>(ds)) : std::string("OpenAL-Unknown");
        }

        const AudioOutputMode outputMode = AudioOutputSettings::instance().GetMode();
        const auto attrs = ContextAttribs(outputMode);
        context = alcCreateContext(device, attrs.data());
        if (!context) {
            Debug::Warning("AudioSystem") << "Context creation with output-mode attributes failed, creating normal context.\n";
            context = alcCreateContext(device, nullptr);
            if (!context) {
                Debug::Error("AudioSystem") << "Failed to create OpenAL context\n";
                alcCloseDevice(device);
                device = nullptr;
                return false;
            }
        }

        if (!alcMakeContextCurrent(context)) {
            Debug::Error("AudioSystem") << "alcMakeContextCurrent failed\n";
            alcDestroyContext(context);
            context = nullptr;
            alcCloseDevice(device);
            device = nullptr;
            return false;
        }

        // Linear, not the inverse-distance default: inverse never reaches silence (past AL_MAX_DISTANCE it stays at
        // ref/max, so everything far away sounded equally loud); linear fades to 0 at each source's maxDistance.
        alDistanceModel(AL_LINEAR_DISTANCE_CLAMPED);

        appliedOutputMode = outputMode;
        Debug::Info("AudioSystem") << "OpenAL initialized on device: " << currentDeviceName << "\n";
        logOutputState();
        return true;
    }

    void shutdownOpenAL() {
        // 0. The music stream's buffers and decoder (needs the context alive).
        const bool wasStream = musicVorbis != nullptr;
        StopMusicStream();

        // 1. Stop and delete the music source
        if (musicSource) {
            alSourceStop(musicSource);
            alDeleteSources(1, &musicSource);
            musicSource = 0;
        }

        // 2. Release music buffer via AssetManager (never delete manually!)
        if (!lastMusicFile.empty()) {
            if (!wasStream) AssetManager::instance().unloadAsset<MusicBuffer>(lastMusicFile);
            lastMusicFile.clear();
            musicBuffer = 0;
        }

        // 3. Entity sources: their records were reset by ChangeOutputDevice (buffers are owned by AssetManager, never
        // delete manually).

        // 4. Flush all ALuint assets from AssetManager.
        // Required before context/device destruction so OpenAL doesn't see dangling buffers.
        AssetManager::instance().clearType<AudioBuffer>();
        AssetManager::instance().clearType<MusicBuffer>();

        // 5. Destroy OpenAL context and device
        if (context) {
            alcMakeContextCurrent(nullptr);
            alcDestroyContext(context);
            context = nullptr;
        }

        if (device) {
            alcCloseDevice(device);
            device = nullptr;
        }

        needsReinit = false;

        Debug::Info("AudioSystem") << "OpenAL shutdown complete\n";
    }


    // LISTENER
    void setListenerFromTransform(const Transform& t) {
        glm::vec3 pos = t.getPosition();

        glm::vec3 deg = t.getRotation();
        glm::quat rot =
            glm::angleAxis(glm::radians(deg.x), glm::vec3(1, 0, 0)) *
            glm::angleAxis(glm::radians(deg.y), glm::vec3(0, 1, 0)) *
            glm::angleAxis(glm::radians(deg.z), glm::vec3(0, 0, 1));

        // Rest-forward is local +X, not +Y: gameplay (InputSystem's fwd = (cos, sin)(rot.z), thruster at local x=-1.8) treats
        // +X as facing at rotation 0. Using +Y put every 3D cue 90 degrees off from what the player sees.
        glm::vec3 fwdEngine = rot * glm::vec3(1, 0, 0);
        glm::vec3 upEngine = rot * glm::vec3(0, 0, 1);

        auto toAL = [](glm::vec3 v) -> glm::vec3 {
            return { v.x, v.z, -v.y };
            };

        glm::vec3 posAL = toAL(pos);
        glm::vec3 fwdAL = toAL(fwdEngine);
        glm::vec3 upAL = toAL(upEngine);

        ALfloat ori[] = { fwdAL.x, fwdAL.y, fwdAL.z, upAL.x, upAL.y, upAL.z };

        alListener3f(AL_POSITION, posAL.x, posAL.y, posAL.z);
        alListenerfv(AL_ORIENTATION, ori);
    }

    // MUSIC SOURCE
    ALuint musicSource = 0;
    ALuint musicBuffer = 0;
    float  musicVolume = 1.0f;

    // ---- Streamed music (OGG Vorbis). The compressed file stays in memory (BlobData, ~7 MB instead of the ~65 MB WAV
    // decoded into one buffer) and kStreamBuffers buffers of kStreamFrames frames each (~1.4 s in all at 48 kHz) are
    // decoded ahead and queued on musicSource, refilled as they finish (UpdateMusic, every audio tick).
    static constexpr int kStreamBuffers = 4;
    static constexpr int kStreamFrames = 16384;
    stb_vorbis* musicVorbis = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> musicBytes;
    std::string musicStreamFile;
    ALuint streamBuffers[kStreamBuffers] = {};
    int    streamChannels = 0;
    int    streamRate = 0;
    bool   streamLoop = true;
    int64_t streamFramesDone = 0;   // frames of the buffers already played (for a resume after a device swap)
    std::vector<short> streamScratch;

    static bool IsStreamedMusic(const std::string& file)
    {
        return file.size() > 4 && (file.compare(file.size() - 4, 4, ".ogg") == 0 || file.compare(file.size() - 4, 4, ".OGG") == 0);
    }

    int64_t StreamPositionFrames()
    {
        ALint offset = 0;
        if (musicSource) alGetSourcei(musicSource, AL_SAMPLE_OFFSET, &offset);
        const int64_t total = musicVorbis ? stb_vorbis_stream_length_in_samples(musicVorbis) : 0;
        const int64_t pos = streamFramesDone + offset;
        return total > 0 ? pos % total : pos;
    }

    // Decodes the next kStreamFrames frames into buf; at the end of the file, back to the start when looping. False
    // when there is nothing left (not looping).
    bool FillStreamBuffer(ALuint buf)
    {
        if (!musicVorbis) return false;
        streamScratch.resize(static_cast<size_t>(kStreamFrames) * streamChannels);
        int frames = 0;
        bool rewound = false;
        while (frames < kStreamFrames) {
            const int got = stb_vorbis_get_samples_short_interleaved(musicVorbis, streamChannels,
                streamScratch.data() + static_cast<size_t>(frames) * streamChannels,
                (kStreamFrames - frames) * streamChannels);
            if (got > 0) { frames += got; rewound = false; continue; }
            // End of the file: done, or (looping) from the start; a file that yields nothing even from there ends too.
            if (!streamLoop || rewound) break;
            stb_vorbis_seek_start(musicVorbis);
            rewound = true;
        }
        if (frames == 0) return false;
        const ALenum format = (streamChannels == 1) ? AL_FORMAT_MONO16 : AL_FORMAT_STEREO16;
        alBufferData(buf, format, streamScratch.data(), frames * streamChannels * static_cast<int>(sizeof(short)), streamRate);
        return true;
    }

    bool StartMusicStream(const std::string& file, bool loop, int64_t startFrame)
    {
        auto blob = AssetManager::instance().loadAsset<BlobData>(file);
        if (!blob || !blob->bytes || blob->bytes->empty()) {
            Debug::Error("AudioSystem") << "Failed to load music: " << file << "\n";
            return false;
        }
        int err = 0;
        stb_vorbis* v = stb_vorbis_open_memory(blob->bytes->data(), static_cast<int>(blob->bytes->size()), &err, nullptr);
        if (!v) {
            AssetManager::instance().unloadAsset<BlobData>(file);
            Debug::Error("AudioSystem") << "Not a valid OGG Vorbis file: " << file << " (stb_vorbis error " << err << ")\n";
            return false;
        }
        const stb_vorbis_info info = stb_vorbis_get_info(v);
        if (info.channels < 1 || info.channels > 2) {
            stb_vorbis_close(v);
            AssetManager::instance().unloadAsset<BlobData>(file);
            Debug::Error("AudioSystem") << "Music must be mono or stereo: " << file << "\n";
            return false;
        }

        musicVorbis = v;
        musicBytes = blob->bytes;
        musicStreamFile = file;
        streamChannels = info.channels;
        streamRate = static_cast<int>(info.sample_rate);
        streamLoop = loop;
        streamFramesDone = 0;
        if (startFrame > 0 && stb_vorbis_seek(musicVorbis, static_cast<unsigned int>(startFrame)))
            streamFramesDone = startFrame;

        alSourceStop(musicSource);
        alSourcei(musicSource, AL_BUFFER, 0);
        alSourcei(musicSource, AL_LOOPING, AL_FALSE);   // the stream loops itself
        alSourcef(musicSource, AL_GAIN, MusicGain());
        alGenBuffers(kStreamBuffers, streamBuffers);
        for (ALuint b : streamBuffers)
            if (FillStreamBuffer(b)) alSourceQueueBuffers(musicSource, 1, &b);
        alSourcePlay(musicSource);
        return true;
    }

    void StopMusicStream()
    {
        if (!musicVorbis) return;
        if (musicSource) {
            alSourceStop(musicSource);
            alSourcei(musicSource, AL_BUFFER, 0);   // unqueues everything
        }
        alDeleteBuffers(kStreamBuffers, streamBuffers);
        for (ALuint& b : streamBuffers) b = 0;
        stb_vorbis_close(musicVorbis);
        musicVorbis = nullptr;
        musicBytes.reset();
        AssetManager::instance().unloadAsset<BlobData>(musicStreamFile);
        musicStreamFile.clear();
    }
    bool   musicPlaying = false; // tracks intent, not AL source state

    void initMusicSource() {
        if (musicSource) {
            alDeleteSources(1, &musicSource);
            musicSource = 0;
        }
        alGenSources(1, &musicSource);
        alSourcef(musicSource, AL_GAIN, musicVolume);
        alSourcei(musicSource, AL_LOOPING, AL_TRUE);
        // Music is non-positional — pin it to the listener so it
        // never attenuates regardless of where the listener moves in the world.
        alSourcei(musicSource, AL_SOURCE_RELATIVE, AL_TRUE);
        alSource3f(musicSource, AL_POSITION, 0.f, 0.f, 0.f);
        alSourcef(musicSource, AL_ROLLOFF_FACTOR, 0.f);
        Debug::Info("AudioSystem") << "Music source initialized\n";
    }

    // SOURCE POOL
    static constexpr int MAX_SOURCES = 32;

    std::vector<ALuint> sourcePool;
    std::vector<bool>   sourceInUse;

    void initSourcePool()
    {
        sourcePool.resize(MAX_SOURCES);
        sourceInUse.assign(MAX_SOURCES, false);

        alGenSources(MAX_SOURCES, sourcePool.data());

        for (ALuint s : sourcePool)
        {
            alSourcef(s, AL_GAIN, 1.0f);
            alSourcei(s, AL_LOOPING, AL_FALSE);
        }

        Debug::Info("AudioSystem")
            << "Initialized " << MAX_SOURCES << " audio sources\n";
    }

    ALuint acquireSource()
    {
        for (size_t i = 0; i < sourcePool.size(); ++i)
        {
            if (!sourceInUse[i])
            {
                ALint state;
                alGetSourcei(sourcePool[i], AL_SOURCE_STATE, &state);
                if (state != AL_PLAYING)
                {
                    sourceInUse[i] = true;
                    return sourcePool[i];
                }
            }
        }
        return 0;
    }

    void releaseSource(ALuint src)
    {
        for (size_t i = 0; i < sourcePool.size(); ++i)
        {
            if (sourcePool[i] == src)
            {
                alSourceStop(src);
                // Stop leaves the source AL_STOPPED, and attaching a new buffer doesn't change that: the next component
                // to get it from the pool looked like a finished one-shot on its first tick and was cleaned up, re-
                // initialised, cleaned up... (explosion.wav reloaded 30x/s for as long as its entity lived). Rewind
                // puts it back to AL_INITIAL.
                alSourceRewind(src);
                alSourcei(src, AL_BUFFER, 0);
                sourceInUse[i] = false;
                return;
            }
        }
    }

};

// keepStereo: leave a stereo file stereo (non-positional playback: music). Otherwise everything is downmixed to mono,
// which positional sources need.
ALuint loadWavALFromMemory(const uint8_t* data, size_t size, bool keepStereo = false)
{
    drwav wav;
    if (!drwav_init_memory(&wav, data, size, nullptr))
    {
        Debug::Error("AudioSystem") << "Failed to init WAV from memory\n";
        return 0;
    }

    unsigned int   channels = wav.channels;
    unsigned int   sampleRate = wav.sampleRate;
    drwav_uint64   totalFrames = wav.totalPCMFrameCount;

    std::vector<float> pcmData(static_cast<size_t>(totalFrames * channels));
    drwav_uint64 framesRead = drwav_read_pcm_frames_f32(&wav, totalFrames, pcmData.data());
    drwav_uninit(&wav);

    if (framesRead != totalFrames)
    {
        Debug::Error("AudioSystem") << "Failed to read WAV frames from memory\n";
        return 0;
    }

    // OpenAL ignores AL_POSITION/HRTF/attenuation for non-mono buffers, so downmix to mono for 3D spatialization.
    if (channels == 2 && keepStereo)
    {
        // Played as is, left/right kept.
    }
    else if (channels == 2)
    {
        std::vector<float> mono(static_cast<size_t>(totalFrames));
        for (size_t i = 0; i < static_cast<size_t>(totalFrames); ++i)
            mono[i] = (pcmData[i * 2] + pcmData[i * 2 + 1]) * 0.5f;
        pcmData = std::move(mono);
        channels = 1;
        Debug::Info("AudioSystem") << "Downmixed stereo WAV to mono for 3D spatialization\n";
    }
    else if (channels > 2)
    {
        std::vector<float> mono(static_cast<size_t>(totalFrames), 0.f);
        float inv = 1.f / static_cast<float>(channels);
        for (size_t i = 0; i < static_cast<size_t>(totalFrames); ++i)
            for (unsigned int ch = 0; ch < channels; ++ch)
                mono[i] += pcmData[i * channels + ch] * inv;
        pcmData = std::move(mono);
        channels = 1;
        Debug::Info("AudioSystem") << "Downmixed multichannel WAV to mono for 3D spatialization\n";
    }

    // 1 after the downmix above, or 2 with keepStereo
    const ALenum format = channels == 2 ? AL_FORMAT_STEREO_FLOAT32 : AL_FORMAT_MONO_FLOAT32;

    // AL errors are sticky until read: clear whatever an earlier, unrelated call left behind (another thread's alSource*
    // on a stale source, an alDeleteBuffers of a still-bound buffer...), or the check below blames this load for it.
    alGetError();

    ALuint buffer = 0;
    alGenBuffers(1, &buffer);
    alBufferData(
        buffer,
        format,
        pcmData.data(),
        static_cast<ALsizei>(totalFrames * channels * sizeof(float)),
        static_cast<ALsizei>(sampleRate)
    );

    if (alGetError() != AL_NO_ERROR)
    {
        Debug::Error("AudioSystem") << "OpenAL error while loading WAV from memory\n";
        alDeleteBuffers(1, &buffer);
        return 0;
    }

    Debug::Info("AudioSystem") << "Loaded WAV from memory into buffer: " << buffer << "\n";
    return buffer;
}



#endif