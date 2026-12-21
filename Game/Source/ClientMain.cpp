#include <iostream>
#include <memory>
#include <string>
#include <cstdlib>
#include <chrono>

#include "Client-Server/OnlineClient.hpp"
#include "Client-Server/OfflineClient.hpp"

#include "game/asteroids.hpp"
#include "game/menu.hpp"
#include "game/settings_menu.hpp"
#include "game/GameActions.hpp"
#include "game/GameVersionInfo.hpp"
#include "Utils/GameVersion.hpp"
#include "Utils/LoadingScreenStyle.hpp"
#include "Utils/DebugKeys.hpp"


#include "NetTFG_Engine.hpp"

#include "Utils/Debug/Debug.hpp"


#include <filesystem>

int main(int argc, char** argv) {

	std::cout << std::filesystem::current_path() << '\n';

#if defined(_DEBUG) || defined(DEBUG)
	Debug::Initialize("Last Chance", true);
#else
	Debug::Initialize("Last Chance", false);
#endif

	// After Debug::Initialize so it lands in the log; before any connection (it travels in CLIENT_HELLO and to the matchmaker).
	GameVersion::Set(ASTEROIDS_GAME_VERSION);


	std::unique_ptr<IGameLogic> gameLogic = std::make_unique<AsteroidShooterClientGame>();
	std::unique_ptr<IGameRenderer> gameRenderer = std::make_unique<AsteroidShooterGameRenderer>();

	gameRenderer->LinkGameLogic(gameLogic.get());

	auto& engine = NetTFG_Engine::Get();


	// After Debug::Initialize: it sets the user data folder the saved bindings are read from.
	RegisterGameActions();

	// The engine's loading screen in the game's language and colours (the match's own steps are labelled in
	// AsteroidShooterGameRenderer::BuildECSLoadPlan).
	{
		LoadingScreenStyle style;
		style.title = "Cargando";
		style.warmUpLabel = "Preparando el escenario";
		style.waitingForServerLabel = "Sincronizando con el servidor";
		style.sceneSetupLabel = "Preparando la escena";
		style.sceneBuildLabel = "Construyendo el escenario";
		style.renderSetupLabel = "Iniciando el renderizado";
		style.interfaceSetupLabel = "Preparando la interfaz";
		style.backgroundColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
		style.barFillColor = glm::vec4(1.0f, 0.42f, 0.08f, 1.0f);   // lava orange
		SetLoadingScreenStyle(style);
	}

	// Matchmaker address: --matchmaker host:port overrides matchmaking.cfg (created with defaults if missing).
	// --gl-debug / --vk-debug: OpenGL debug context or Vulkan validation layers, driver errors go to the log (same as
	// NETTFG_GL_DEBUG=1 / NETTFG_VK_DEBUG=1; the layers come with the Vulkan SDK).
	// --renderer=vulkan|opengl: graphics API to try first this launch (default: the settings' choice, Vulkan).
	// --debug: debug keys on (F1..F5 quality preset, F6 capture per upscaler, F7 capture per preset, F8 capture per anti-aliasing technique, F9 freeze scene,
	// F11 final frame capture,
	// F12 render dump; see
	// Utils/DebugKeys.hpp). Without it those keys do nothing.
	MatchmakerAddress matchmaker = LoadMatchmakerAddress();
	for (int i = 1; i < argc; ++i) {
		const std::string arg = argv[i];
		if (arg == "--matchmaker" && i + 1 < argc) {
			if (!ParseHostPort(argv[++i], matchmaker)) {
				Debug::Error("Client") << "Invalid --matchmaker value, expected host:port\n";
			}
		}
		else if (arg == "--gl-debug" || arg == "--vk-debug") {
			AppWindow::requestDebugContext(true);
		}
		else if (arg.rfind("--screenshot-after=", 0) == 0) {
			// Testing aid: saves Render/screenshot_<api>.png after that many seconds and closes.
			ClientWindow::SetScreenshotAfter(std::atof(arg.c_str() + 19));
		}
		else if (arg == "--renderer=vulkan" || arg == "--renderer=opengl") {
			AppWindow::requestBackend(arg == "--renderer=vulkan" ? rhi::Backend::Vulkan : rhi::Backend::OpenGL);
			Debug::Info("Client") << arg << ": trying that graphics API first\n";
		}
		else if (arg == "--debug") {
			DebugKeys::Enable();
			Debug::Info("Client") << "--debug: debug keys on (F1-F5 preset, F6 upscaler captures, F7 preset captures, F8 anti-aliasing captures, F9 freeze, F11 capture, F12 render dump)\n";
		}
	}
	g_matchmaker.SetServer(matchmaker);
	Debug::Info("Client") << "Matchmaker at " << matchmaker.host << ":" << matchmaker.port << "\n";



	OnlineClient* onlineClient = new OnlineClient(std::move(gameLogic), std::move(gameRenderer), "online_level.bin");
	// The big meshes' CPU work starts while the player still waits in the lobby (alpha test 2026-11-11: decoding and
	// uploading the level took 7-17 s median per match). The level is still released when the match is left.
	onlineClient->prefetchMeshes = { "tile.glb", "pilar.glb", "ship_low.glb", "lava.glb", "laser_beam.glb", GLOW_VOLUME_MESH };
	engine.RegisterClient(1, onlineClient);

	std::unique_ptr<IGameLogic> menuLogic = std::make_unique<StartScreenGame>();
	std::unique_ptr<IGameRenderer> menuRenderer = std::make_unique<StartScreenGameRenderer>();

	menuRenderer->LinkGameLogic(menuLogic.get());

	engine.RegisterClient(MENU_SCENE_ID, new OfflineClient(std::move(menuLogic), std::move(menuRenderer), "menu.bin"));

	// Settings scene uses OfflineClient too, since it doesn't connect anywhere.
	std::unique_ptr<IGameLogic> settingsLogic = std::make_unique<SettingsScreenGame>();
	std::unique_ptr<IGameRenderer> settingsRenderer = std::make_unique<SettingsScreenGameRenderer>();

	settingsRenderer->LinkGameLogic(settingsLogic.get());

	engine.RegisterClient(SETTINGS_SCENE_ID, new OfflineClient(std::move(settingsLogic), std::move(settingsRenderer), "settings.bin"));

	engine.ActivateClient(MENU_SCENE_ID);
	engine.Start(800, 600, "Last Chance");

	Debug::Shutdown();

	return 0;

}