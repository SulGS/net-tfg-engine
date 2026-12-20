#ifndef START_SCREEN_GAME
#define START_SCREEN_GAME

#include "Render/RenderIncludes.hpp"
#include "netcode/netcode_common.hpp"
#include <memory>
#include <cstring>
#include "Utils/Input.hpp"
#include "Render/IGameRenderer.hpp"
#include <math.h>
#include <cmath>
#include "ecs/ecs.hpp"
#include "ecs/ecs_gamelogic.hpp"
#include "ecs/ecs_common.hpp"
#include "Render/IECSGameRenderer.hpp"
#include "ecs/UI/UIButton.hpp"
#include "ecs/UI/UIImage.hpp"
#include "ecs/UI/UIText.hpp"
#include "ecs/UI/UIElement.hpp"
#include "NetTFG_Engine.hpp"
#include "Matchmaking/MatchmakingClient.hpp"
#include "Client-Server/OnlineClient.hpp"
#include "Utils/GameVersion.hpp"
#include "Utils/DebugKeys.hpp"

#include <openssl/evp.h>

#include "settings_menu.hpp"

// Id used to register this scene in main().
inline constexpr int MENU_SCENE_ID = 0;

// Player's form; survives the ECS rebuild when entering/leaving settings or a match.
struct MenuFormMemory {
    std::string clientName;
};

inline MenuFormMemory g_menuForm;

// Lives outside the ECS so a search isn't tied to one menu world. Its server
// address is set in main() from --matchmaker or matchmaking.cfg.
inline MatchmakingClient g_matchmaker;

// The connection to the game server (ActivateClientAsync of the online client), also outside the ECS: the menu world
// is rebuilt when going to settings and back, and the old per-world flag let a rebuilt menu connect a second time
// while the first connection was still running (alpha test 2026-11-11, two crashes). The async callback only writes
// here; the menu reads it every frame.
class GameConnectionState {
public:
    bool IsConnecting() const { return connecting_.load(); }

    // False if a connection is already running.
    bool TryBegin() {
        bool expected = false;
        return connecting_.compare_exchange_strong(expected, true);
    }

    // From the Connect thread when the attempt ends.
    void Finish(bool success, const std::string& errorMessage) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!success) {
                failed_ = true;
                errorMessage_ = errorMessage;
            }
        }
        connecting_.store(false);
    }

    // The failure of the last attempt, once (the menu shows it and resets its button).
    bool TakeFailure(std::string& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!failed_) return false;
        failed_ = false;
        message = errorMessage_;
        return true;
    }

private:
    std::atomic<bool> connecting_{ false };
    std::mutex mutex_;
    bool failed_ = false;
    std::string errorMessage_;
};

inline GameConnectionState g_gameConnection;

// Marks the menu's settings button, disabled while connecting (see ConnectButtonSystem).
class MenuSettingsButton : public IComponent {};

struct StartScreenGameState {
    bool spacePressed;
    int frameCount;
};

// Search/cancel button state: pressed is an edge (consumed once), busy is level
// (lasts while connecting to the game server, when the button can't be used).
class ConnectButton : public IComponent {
public:
    bool pressed = false;
    bool busy = false;

    void Press() {
        pressed = true;
    }

    // Devuelve true una sola vez por pulsacion.
    bool ConsumePress() {
        if (!pressed) return false;
        pressed = false;
        return true;
    }

    // Intento terminado en error: descarta la pulsacion pendiente, si la hay,
    // para que no se reintente sola.
    void Reset() {
        pressed = false;
        busy = false;
    }
};

class ConnectionData : public IComponent {
public:
    std::string ip;
    std::string port;
    std::string clientName;
    bool goingToConnect = false;
    bool connecting = false;   // this world already handed its request to g_gameConnection

    ConnectionData() : ip(""), port(""), clientName(""), goingToConnect(false), connecting(false) {}
    ConnectionData(const std::string& ip, const std::string& port, const std::string& clientName)
        : ip(ip), port(port), clientName(clientName), goingToConnect(false), connecting(false) {
    }
};

class TextAnimationData : public IComponent {
public:
    bool active = false;
    float remainTime = 0.25f; // seconds until the next dot (time, not frames: same pace at any frame rate)
    int currentState = 0;

    std::string baseText = "Conectando";
    std::string errorMessage = "";
};

// Single place to write connection status text, instead of repeating the query in every branch.
// animated = message followed by cycling dots; otherwise message is shown as is.
inline void SetConnectStatus(EntityManager& em, bool animated, const std::string& message) {
    auto query = em.CreateQuery<UIElement, UIText, TextAnimationData>();
    for (auto [entity, element, text, animData] : query) {
        animData->active = animated;
        if (animated) {
            animData->baseText = message;
        }
        else {
            animData->errorMessage = message;
        }
    }
}

// Only writer of the Connect button's isInteractable: clickable except while connecting to the game server.
class ConnectButtonSystem : public ISystem {
public:
    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override {
        auto query = entityManager.CreateQuery<UIButton, ConnectButton>();
        const bool connecting = g_gameConnection.IsConnecting();
        for (auto [entity, button, connectBtn] : query) {
            button->isInteractable = !connectBtn->busy && !connecting;
        }

        // Leaving for settings while connecting left the online client active behind the menu (alpha test 2026-11-11).
        auto settingsQuery = entityManager.CreateQuery<UIButton, MenuSettingsButton>();
        for (auto [entity, button, tag] : settingsQuery) {
            button->isInteractable = !connecting;
        }
    }
};

// Animates text only — no longer touches UIButton (removed to avoid grabbing an arbitrary button).
class TextAnimationSystem : public ISystem {
    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override {
        auto query = entityManager.CreateQuery<UIElement, UIText, TextAnimationData>();

        for (auto [entity, element, text, animData] : query) {
            if (!animData->active)
            {
                text->text = animData->errorMessage;
                continue;
            }

            animData->remainTime -= deltaTime;
            if (animData->remainTime <= 0.0f) {
                animData->currentState = (animData->currentState + 1) % 4;
                animData->remainTime += 0.25f;
                // 1, 2, 3 and 0 dots.
                const int dots = (animData->currentState + 1) % 4;
                text->text = animData->baseText + std::string(dots, '.');
            }
        }
    }
};

class StartScreenInputSystem : public ISystem {
public:
    void Update(EntityManager& entityManager, std::vector<EventEntry>& events, bool isServer, float deltaTime) override {
        auto query = entityManager.CreateQuery<ConnectionData>();

        for (auto [entity, conn] : query) {

            if (conn->goingToConnect && !conn->connecting) {
                conn->connecting = true;
                if (!g_gameConnection.TryBegin()) {
                    // A connection from an earlier menu world is still running; it finishes (or fails) on its own.
                    Debug::Warning("StartScreen") << "Already connecting to a game server, request ignored\n";
                    continue;
                }

                Debug::Info("StartScreen") << "Connecting to server at " << conn->ip << ":" << conn->port << "\n";
                // Captures nothing of this world: it can be rebuilt (or gone) by the time the callback runs.
                NetTFG_Engine::Get().ActivateClientAsync(1,
                    [](int id, ConnectionCode code) {
                        if (code == CONN_SUCCESS) {
                            Debug::Info("StartScreen") << "Client " << id << " activated!\n";
                            // Deferred (not DeactivateClient) since client 0 may still be mid-tick on this background thread.
                            // Whichever menu scene is showing goes away (settings is disabled while connecting, but just in case).
                            auto& engine = NetTFG_Engine::Get();
                            if (engine.IsClientActive(MENU_SCENE_ID)) engine.RequestDeactivateClient(MENU_SCENE_ID);
                            if (engine.IsClientActive(SETTINGS_SCENE_ID)) engine.RequestDeactivateClient(SETTINGS_SCENE_ID);
                            g_gameConnection.Finish(true, "");
                            return;
                        }

                        Debug::Error("StartScreen") << "Client " << id << " failed: " << code << "\n";
                        std::string message;
                        if (code == CONN_VERSION_MISMATCH) {
                            // Same thread as SetupClient, so the server's version is already stored.
                            const auto* online = dynamic_cast<const OnlineClient*>(NetTFG_Engine::Get().GetClient(id));
                            const std::string serverVersion = online ? online->GetServerGameVersion() : "";
                            message = serverVersion.empty()
                                ? "Versión incompatible con el servidor (tienes la v" + GameVersion::Get() + "). Actualiza el juego"
                                : "Versión incompatible: tienes la v" + GameVersion::Get()
                                    + " y el servidor usa la v" + serverVersion + ". Actualiza el juego";
                        }
                        else if (code == CONN_MATCH_ABORTED) {
                            message = "La partida se canceló: no llegaron suficientes jugadores. Vuelve a buscar partida";
                        }
                        else if (code == CONN_TIMEOUT) {
                            message = "La partida no llegó a empezar. Vuelve a buscar partida";
                        }
                        else if (code == CONN_BUSY) {
                            message = "Ya hay una conexión en curso";
                        }
                        g_gameConnection.Finish(false, message);
                    }, conn->ip, stoi(conn->port), conn->clientName);
            }

        }
    }
};



class StartScreenGame : public IECSGameLogic {
public:
    std::unique_ptr<IGameLogic> Clone() const override {
        return std::make_unique<StartScreenGame>();
    }

    InputBlob GenerateLocalInput() override {
        InputBlob buf = MakeZeroInputBlob();
        return buf;
    }

    void GameState_To_ECSWorld(const GameStateBlob& state) override {
        StartScreenGameState s = *reinterpret_cast<const StartScreenGameState*>(state.data);

        // Nothing to sync from state into ECS for this simple screen.
    }

    void ECSWorld_To_GameState(GameStateBlob& state) override {
        StartScreenGameState& s = *reinterpret_cast<StartScreenGameState*>(state.data);

        s.frameCount++;

        auto query = world.GetEntityManager().CreateQuery<ConnectionData>();
        for (auto [entity, connData] : query) {

            if (connData->goingToConnect) {
                s.spacePressed = true;
            }
        }

        state.len = sizeof(StartScreenGameState);
    }

    bool CompareStates(const GameStateBlob& a, const GameStateBlob& b) const override {
        return std::memcmp(a.data, b.data, sizeof(StartScreenGameState)) == 0;
    }

    void InitECSLogic(GameStateBlob& state) override {
        StartScreenGameState* s = reinterpret_cast<StartScreenGameState*>(state.data);

        s->spacePressed = false;
        s->frameCount = 0;
        state.len = sizeof(StartScreenGameState);

        world.GetEntityManager().RegisterComponentType<ConnectionData>();

        Entity player = world.GetEntityManager().CreateEntity();
        world.GetEntityManager().AddComponent<Playable>(player, Playable{ 0, MakeZeroInputBlob(), true });
        world.GetEntityManager().AddComponent<ConnectionData>(player, ConnectionData{ "", "", "" });

        world.AddSystem(std::make_unique<StartScreenInputSystem>());

        printf("[StartScreen] Game logic initialized!\n");
    }

    void HashState(const GameStateBlob& state, uint8_t(&outHash)[SHA256_DIGEST_LENGTH]) const override {
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        if (!ctx) throw std::runtime_error("Failed to create EVP_MD_CTX");

        if (1 != EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr)) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("EVP_DigestInit_ex failed");
        }

        // No data to hash yet (would normally call EVP_DigestUpdate here).

        unsigned int len = 0;
        if (1 != EVP_DigestFinal_ex(ctx, outHash, &len)) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("EVP_DigestFinal_ex failed");
        }

        EVP_MD_CTX_free(ctx);
    }

    void PrintState(const GameStateBlob& state) const override {
        StartScreenGameState s;
        std::memcpy(&s, state.data, sizeof(StartScreenGameState));
        printf("=== Start Screen State ===\n");
        printf("Space Pressed: %s\n", s.spacePressed ? "YES" : "NO");
        printf("Frame Count: %d\n", s.frameCount);
        printf("==========================\n");
    }
};

class StartScreenGameRenderer : public IECSGameRenderer {
public:
    void GameState_To_ECSWorld(const GameStateBlob& state) override {
        StartScreenGameState s = *reinterpret_cast<const StartScreenGameState*>(state.data);

    }


    void InitECSRenderer(const GameStateBlob& state, AppWindow* window) override {
        this->window = window;
        StartScreenGameState s;
        std::memcpy(&s, state.data, sizeof(StartScreenGameState));

        EntityManager& em = world.GetEntityManager();

        em.RegisterComponentType<TextAnimationData>();
        world.AddSystem(std::make_unique<TextAnimationSystem>());

        // Connect button state; must be registered before it's used below.
        em.RegisterComponentType<ConnectButton>();

        world.AddSystem(std::make_unique<ConnectButtonSystem>());

        Entity camera = em.CreateEntity();
        Transform* camTrans = em.AddComponent<Transform>(camera, Transform{});
        camTrans->setPosition(glm::vec3(0.0f, 0.0f, 2.0f));
        Camera* camSettings = em.AddComponent<Camera>(camera, Camera{});
        camSettings->setOrthographic(-100.0f, 100.0f, -100.0f, 100.0f, 0.1f, 100.0f);
        camSettings->setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        camSettings->setUp(glm::vec3(0.0f, 1.0f, 0.0f));

        // Create text field (LOWER layer = rendered first, behind other elements)
        Entity nameField = em.CreateEntity();
        UIElement* element = em.AddComponent<UIElement>(nameField);
        element->anchor = UIAnchor::TOP_LEFT;
        element->position = glm::vec2(100.0f, 100.0f);
        element->size = glm::vec2(300.0f, 40.0f);
        element->isVisible = true;
        element->layer = 1;

        UITextField* nameInput = em.AddComponent<UITextField>(nameField);
        nameInput->id = "name_input";
        nameInput->placeholderText = "Nickname...";
        nameInput->fontSize = 16.0f;
        nameInput->padding = 10.0f;
        nameInput->maxLength = MatchmakingProtocol::MAX_NAME_LENGTH;
        nameInput->text = g_menuForm.clientName;

        Entity buttonElement = em.CreateEntity();
        element = em.AddComponent<UIElement>(buttonElement, UIElement{});
        element->anchor = UIAnchor::TOP_LEFT;
        element->position = glm::vec2(100.0f, 160.0f);
        element->size = glm::vec2(300.0f, 40.0f);
        element->layer = 10;  // higher layer number renders on top

        UIButton* button = em.AddComponent<UIButton>(buttonElement);
        button->text = "Buscar partida";

        // onClick only records the press; ConnectButtonSystem disables the button once busy == true.
        ConnectButton* connectBtn = em.AddComponent<ConnectButton>(buttonElement);
        button->onClick = [connectBtn]() {
            connectBtn->Press();
            };

        Entity startText = em.CreateEntity();
        element = em.AddComponent<UIElement>(startText, UIElement{});
        element->anchor = UIAnchor::CENTER;
        element->position = glm::vec2(0.0f, 0.0f);
        element->size = glm::vec2(400.0f, 80.0f);
        element->pivot = glm::vec2(0.5f, 0.5f);
        element->layer = 10;

        UIText* text = em.AddComponent<UIText>(startText, UIText{});
        text->text = "";
        text->fontSize = 18.0f;
        text->SetColor(1.0f, 1.0f, 1.0f, 1.0f);
        text->SetFont("default");

        Entity imageEntity = em.CreateEntity();
        UIElement* imgElement = em.AddComponent<UIElement>(imageEntity, UIElement{});
        imgElement->anchor = UIAnchor::BOTTOM_RIGHT;
        imgElement->position = glm::vec2(-400.0f, -400.0f);
        imgElement->size = glm::vec2(400.0f, 400.0f);
        imgElement->layer = 5;
        UIImage* imgComp = em.AddComponent<UIImage>(imageEntity, UIImage{});
        imgComp->texturePath = "spaceboard.png";


        em.AddComponent<TextAnimationData>(startText);

        // Game version in the bottom-left corner, so a "can't connect" report says which build it came from.
        if (GameVersion::IsSet()) {
            Entity versionText = em.CreateEntity();
            element = em.AddComponent<UIElement>(versionText, UIElement{});
            element->anchor = UIAnchor::BOTTOM_LEFT;
            element->position = glm::vec2(10.0f, -30.0f);
            element->size = glm::vec2(300.0f, 20.0f);
            element->layer = 10;

            UIText* version = em.AddComponent<UIText>(versionText, UIText{});
            version->text = "v" + GameVersion::Get();
            // Launched with --debug (debug keys on): said next to the version, to see at a glance that the flag took, with
            // the graphics backend really running (not the setting: the engine falls back to the other one on failure).
            if (DebugKeys::Enabled())
                version->text += std::string("  Debug  ") + rhi::BackendName(rhi::D().Info().backend);
            version->fontSize = 12.0f;
            version->SetColor(1.0f, 1.0f, 1.0f, 0.6f);
            version->SetFont("default");
        }

        // Settings entry button; just requests the scene change.
        Entity settingsButton = em.CreateEntity();
        element = em.AddComponent<UIElement>(settingsButton, UIElement{});
        element->anchor = UIAnchor::TOP_LEFT;
        element->position = glm::vec2(100.0f, 210.0f);
        element->size = glm::vec2(300.0f, 40.0f);
        element->layer = 10;

        em.RegisterComponentType<MenuSettingsButton>();
        UIButton* settingsBtn = em.AddComponent<UIButton>(settingsButton);
        em.AddComponent<MenuSettingsButton>(settingsButton);
        settingsBtn->text = "Ajustes";
        settingsBtn->onClick = [nameInput]() {
            if (g_gameConnection.IsConnecting()) return;   // also disabled by ConnectButtonSystem
            // Guarda el formulario antes de que este mundo se destruya.
            g_menuForm.clientName = nameInput->text;
            // Una partida encontrada mientras se esta en ajustes no tendria quien la recogiera.
            g_matchmaker.Cancel();
            OpenSettingsFrom(MENU_SCENE_ID);
            };

		Entity exitButton = em.CreateEntity();
		element = em.AddComponent<UIElement>(exitButton, UIElement{});
		element->anchor = UIAnchor::TOP_LEFT;
		element->position = glm::vec2(100.0f, 260.0f);
		element->size = glm::vec2(300.0f, 40.0f);
		element->layer = 10;

		UIButton* exitBtn = em.AddComponent<UIButton>(exitButton);
		exitBtn->text = "Salir";
		exitBtn->onClick = []() {
			ClientWindow::GetWindow()->close();
			};

        Entity player = em.CreateEntity();
        em.AddComponent<Playable>(player, Playable{ 0, MakeZeroInputBlob(), true });

        renderDataTransferToLogicCallback = [](IECSGameLogic* logic, IECSGameRenderer* renderer) {
            if (!logic) {
                return;
            }

            StartScreenGame* gameLogic = dynamic_cast<StartScreenGame*>(logic);
            StartScreenGameRenderer* gameRenderer = dynamic_cast<StartScreenGameRenderer*>(renderer);
            if (!gameLogic || !gameRenderer) {
                return;
            }

            auto& em2 = gameLogic->world.GetEntityManager();
            auto& em = gameRenderer->world.GetEntityManager();

            // One snapshot per frame; the search itself runs on the matchmaker's own thread.
            const MatchmakingStatus mm = g_matchmaker.GetStatus();

            auto connQuery = em2.CreateQuery<ConnectionData>();

            for (auto [connEntity, connData] : connQuery) {

                // Frozen while searching/connecting: it's the id the game server expects.
                if (!mm.IsSearching() && !connData->goingToConnect) {
                    auto query = em.CreateQuery<UIElement, UITextField>();
                    for (auto [entity, element, textField] : query) {
                        if (textField->id == "name_input") {
                            connData->clientName = textField->text;
                        }
                    }
                }

                // Query keys off the button's state component, not just "any UIButton".
                auto buttonQuery = em.CreateQuery<UIButton, ConnectButton>();

                for (auto [buttonEntity, button, connectBtn] : buttonQuery) {

                    std::string failure;
                    if (g_gameConnection.TakeFailure(failure))
                    {
                        connData->goingToConnect = false;
                        connData->connecting = false;
                        connectBtn->Reset();
                        SetConnectStatus(em, false, !failure.empty()
                            ? failure
                            : "Error conectando a la partida " + connData->ip + ":" + connData->port);
                    }
                    else if (g_gameConnection.IsConnecting() && !connData->goingToConnect) {
                        // Menu rebuilt while a connection runs: show it instead of offering a new search.
                        connectBtn->busy = true;
                        SetConnectStatus(em, true, "Conectando a la partida");
                    }
                    else if (connectBtn->ConsumePress()) {
                        if (mm.IsSearching()) {
                            g_matchmaker.Cancel();
                            SetConnectStatus(em, false, "Búsqueda cancelada");
                        }
                        else if (!MatchmakingProtocol::IsValidPlayerName(connData->clientName)) {
                            SetConnectStatus(em, false, "Nickname inválido: 1-"
                                + std::to_string(MatchmakingProtocol::MAX_NAME_LENGTH)
                                + " letras, números, - o _");
                        }
                        else {
                            g_menuForm.clientName = connData->clientName;
                            g_matchmaker.Start(connData->clientName);
                            SetConnectStatus(em, true, "Buscando partida");
                        }
                    }
                    else if (mm.state == MatchmakingState::Ready && !connData->goingToConnect) {
                        g_matchmaker.Reset();
                        connData->ip = mm.ip;
                        connData->port = std::to_string(mm.port);
                        connData->clientName = mm.playerName;
                        connData->goingToConnect = true;  // StartScreenInputSystem takes it from here
                        connectBtn->busy = true;
                        SetConnectStatus(em, true, mm.reconnecting
                            ? "Volviendo a tu partida"
                            : "Partida encontrada, conectando");
                    }
                    else if (mm.state == MatchmakingState::Failed) {
                        g_matchmaker.Reset();
                        SetConnectStatus(em, false, mm.error);
                    }
                    else if (mm.state == MatchmakingState::Waiting) {
                        SetConnectStatus(em, true, "Buscando partida (" + std::to_string(mm.queued)
                            + "/" + std::to_string(mm.needed) + ")");
                    }
                    else if (mm.state == MatchmakingState::Starting) {
                        SetConnectStatus(em, true, "Preparando partida");
                    }

                    button->text = mm.IsSearching() ? "Cancelar" : "Buscar partida";
                }
            }



            };


        AudioManager::SetMusicVolume(0.25f);
        AudioManager::PlayMusic("BandaSonora.ogg", true);   // streamed (OGG Vorbis)
    }

    void Interpolate(const GameStateBlob& previousServerState,
        const GameStateBlob& currentServerState,
        const GameStateBlob& previousLocalState,
        const GameStateBlob& currentLocalState,
        GameStateBlob& renderState,
        float serverInterpolation,
        float localInterpolation) override {

        // For a simple start screen, just copy the current server state
        const StartScreenGameState& currServer = *reinterpret_cast<const StartScreenGameState*>(currentServerState.data);
        StartScreenGameState& rend = *reinterpret_cast<StartScreenGameState*>(renderState.data);

        rend = currServer;
    }

    ~StartScreenGameRenderer() override {
    }

private:
    AppWindow* window;
};

#endif