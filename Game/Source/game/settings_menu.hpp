#ifndef SETTINGS_SCENE_HPP
#define SETTINGS_SCENE_HPP

// Escena de ajustes graficos (IECSGameLogic + IECSGameRenderer propios, como StartScreenGame).
// RenderSettings es estado local de la maquina: no entra en el GameStateBlob ni viaja por red.
// Los widgets son una vista de RenderSettings (SettingsPanelSystem los resincroniza cada frame), nunca una copia.

#include "Render/RenderIncludes.hpp"
#include "ecs/ecs.hpp"
#include "ecs/ecs_common.hpp"
#include "ecs/UI/UIButton.hpp"
#include "ecs/UI/UIImage.hpp"
#include "ecs/UI/UIScrollView.hpp"
#include "ecs/UI/UIText.hpp"
#include "ecs/UI/UIElement.hpp"
#include "ecs/UI/UISlider.hpp"
#include "ecs/UI/UIDropdown.hpp"
#include "ecs/ecs_gamelogic.hpp"
#include "Render/IECSGameRenderer.hpp"
#include <openssl/evp.h>

#include "Render/Render pipeline/RenderSettings.hpp"
#include "NetTFG_Engine.hpp"
#include "Utils/Input.hpp"
#include "Utils/InputMap.hpp"
#include "Utils/DebugKeys.hpp"

#include <string>
#include <vector>
#include <functional>
#include <cstdlib>
#include <climits>
#include <algorithm>
#include <memory>
#include <cstring>
#include <stdexcept>

// Navegacion: esta escena no sabe que existe el menu, solo guarda de donde vino y vuelve alli.

// Id con el que registras esta escena en main().
inline constexpr int SETTINGS_SCENE_ID = 2;

inline int g_settingsReturnScene = 0;

// Activacion y baja se difieren con Request*Client (aplicadas entre ticks) para evitar un
// use-after-free si el onClick, corriendo en el hilo de render, activara/desactivara sincronamente.
inline void OpenSettingsFrom(int callerScene)
{
    g_settingsReturnScene = callerScene;

    auto& engine = NetTFG_Engine::Get();
    engine.RequestActivateClient(SETTINGS_SCENE_ID);
    engine.RequestDeactivateClient(callerScene);
}

// Graficos, audio y controles. Todo se aplica en vivo; esto solo lo persiste.
inline bool SaveAllSettings()
{
    const bool render = RenderSettings::instance().save();
    const bool audio = AudioManager::SaveAudioSettings();
    const bool input = InputMap::Get().Save();
    return render && audio && input;
}

inline void CloseSettings()
{
    auto& engine = NetTFG_Engine::Get();
    engine.RequestActivateClient(g_settingsReturnScene);
    engine.RequestDeactivateClient(SETTINGS_SCENE_ID);
}


// Helpers
namespace SettingsUI
{
    inline std::string FmtBool(bool v) { return v ? "Activado" : "Desactivado"; }

    // Nombres de nivel genericos: los usan el preset y los ajustes sueltos expuestos como nivel (sombras, luces),
    // para que un jugador casual elija "Alto" en vez de un numero crudo.
    inline std::vector<std::string> TierNames()
    {
        return { "Muy bajo", "Bajo", "Medio", "Alto", "Ultra" };
    }

    inline std::vector<std::string> PresetNames()
    {
        // El orden debe coincidir con enum class QualityPreset.
        return TierNames();
    }

    // Nombre del preset. Sale de PresetNames() a proposito: el dropdown y el
    // mensaje de estado tienen que decir lo mismo, y con dos listas separadas
    // se acaban desincronizando.
    inline std::string FmtPreset(QualityPreset preset)
    {
        const std::vector<std::string> names = PresetNames();
        const int index = static_cast<int>(preset);
        if (index < 0 || index >= static_cast<int>(names.size()))
            return "?";
        return names[index];
    }

    // Indice de la opcion mas cercana. Necesario porque los presets escriben
    // valores que pueden no estar en la lista del dropdown.
    inline int IndexOfNearest(const std::vector<int>& opts, int value)
    {
        int best = 0;
        int bestDiff = INT_MAX;
        for (size_t i = 0; i < opts.size(); ++i)
        {
            int d = std::abs(opts[i] - value);
            if (d < bestDiff) { bestDiff = d; best = static_cast<int>(i); }
        }
        return best;
    }

    // Resolucion exacta si esta en la lista; si no (p. ej. una guardada en otro monitor), la de area mas parecida.
    inline int IndexOfNearestResolution(const std::vector<std::pair<int, int>>& opts, int w, int h)
    {
        int best = 0;
        long long bestDiff = LLONG_MAX;
        for (size_t i = 0; i < opts.size(); ++i)
        {
            if (opts[i].first == w && opts[i].second == h) return static_cast<int>(i);
            const long long d = std::llabs(static_cast<long long>(opts[i].first) * opts[i].second
                - static_cast<long long>(w) * h);
            if (d < bestDiff) { bestDiff = d; best = static_cast<int>(i); }
        }
        return best;
    }

    // Resolucion de SSAO/SSR: divisor de la de render (RenderSettings::set*ResolutionScale), de mejor a peor.
    inline const std::vector<int>& ScreenSpaceScales()
    {
        static const std::vector<int> scales = { 1, 2, 4 };
        return scales;
    }
    // Para el jugador es una calidad: Alta = resolucion completa, Media = mitad, Baja = un cuarto.
    inline std::vector<std::string> ScreenSpaceQualityNames() { return { "Alta", "Media", "Baja" }; }
    inline int IndexOfScreenSpaceScale(int scale) { return IndexOfNearest(ScreenSpaceScales(), scale); }
    inline int ScreenSpaceScaleAt(int idx)
    {
        const auto& scales = ScreenSpaceScales();
        return (idx >= 0 && idx < static_cast<int>(scales.size())) ? scales[idx] : 2;
    }

    inline std::vector<std::string> IntOptionNames(const std::vector<int>& opts,
        const std::string& suffix)
    {
        std::vector<std::string> names;
        names.reserve(opts.size());
        for (int v : opts) names.push_back(std::to_string(v) + suffix);
        return names;
    }
}

// Componentes

// Estado del panel. Se crea una unica instancia.
class SettingsPanelData : public IComponent
{
public:
    int tab = 0;
    int tabCount = 1;   // lo rellena SettingsPanel::Build (LB/RB recorren las pestanas)

    // Zona con scroll de las filas (la comparten todas las pestanas: mide solo las filas visibles). Al cambiar de
    // pestana vuelve arriba.
    Entity rowsView = 0;
    int shownTab = -1;

    // Capa a la que se sube temporalmente un dropdown abierto para que su
    // popup no quede tapado por las filas de debajo.
    int popupLayer = 0;

    // Recreaciones pendientes. Las levanta quien cambia el ajuste y las
    // atiende el sistema en el frame siguiente, no el onClick.
    bool pendingShadowReInit = false;
    bool pendingRenderReInit = false;

    // Ayuda del ajuste senalado (SettingsWidget::hint); vacia si no hay ninguno.
    std::string hint;

    // Mensaje temporal de confirmacion.
    std::string statusMessage;
    float statusTimer = 0.0f;

    void SetStatus(const std::string& message, float seconds = 2.5f)
    {
        statusMessage = message;
        statusTimer = seconds;
    }
};

// Va en cada entidad del panel: controla visibilidad y sincronizacion.
class SettingsWidget : public IComponent
{
public:
    enum class Vis
    {
        Tab,      // visible solo si su pestana es la activa
        Always    // cabecera, pestanas y pie
    };

    Vis vis = Vis::Tab;
    int tab = 0;

    // Capa normal de la entidad, para poder restaurarla tras subir un popup.
    int normalLayer = 0;

    // Callbacks de lectura. Solo se rellena el que corresponda al tipo de
    // widget de la entidad; el sistema los usa para reescribir la UI desde
    // RenderSettings en cada frame.
    std::function<std::string()> readText;    // UIText / UIButton
    std::function<float()>       readSlider;  // UISlider
    std::function<int()>         readChoice;  // UIDropdown (indice)

    // Opcional: si devuelve false el widget se ve (atenuado) pero no se puede usar: ajustes que otro deja sin
    // efecto, como la resolucion de ventana en "Sin bordes" o la nitidez del TAA sin el. Se pone con EnableWhen.
    std::function<bool()>        enabled;

    // Explicacion para el jugador de que hace el ajuste, mostrada bajo las pestanas mientras el raton o el foco del
    // mando/teclado esta sobre el. Se pone con SettingsPanel::Hint.
    std::string hint;
};

// Sistema del renderer de ajustes: visibilidad por pestana, sincroniza widgets desde
// RenderSettings, y deja un solo dropdown abierto a la vez (subido de capa).
class SettingsPanelSystem : public ISystem
{
public:
    void Update(EntityManager& entityManager,
        std::vector<EventEntry>& events,
        bool isServer,
        float deltaTime) override
    {
        SettingsPanelData* data = nullptr;
        auto dataQuery = entityManager.CreateQuery<SettingsPanelData>();
        for (auto [entity, d] : dataQuery) data = d;
        if (!data) return;

        // 0. Recreaciones diferidas y temporizador del mensaje (el generico solo se pone si no hay uno mejor ya puesto).
        if (data->pendingRenderReInit)
        {
            data->pendingRenderReInit = false;
            data->pendingShadowReInit = false;
			requestRenderReinit = true;
            if (data->statusMessage.empty()) data->SetStatus("Cambios gráficos aplicados");
        }
        else if (data->pendingShadowReInit)
        {
            data->pendingShadowReInit = false;
            requestRenderReinit = true;
            if (data->statusMessage.empty()) data->SetStatus("Sombras actualizadas");
        }

        // Resultado de una reasignacion de controles (pestana Controles).
        InputMap& input = InputMap::Get();
        const std::string captureMessage = input.TakeCaptureMessage();
        if (!captureMessage.empty()) data->SetStatus(captureMessage, 3.5f);

        // Mando: LB/RB cambian de pestana, B (o Esc) vuelve al menu. No con un desplegable abierto (B lo cierra, lo
        // atiende UIUpdateSystem) ni esperando una tecla nueva. Consulta en vivo: m_openDropdown es del frame anterior.
        bool anyDropdownOpen = false;
        {
            auto openQuery = entityManager.CreateQuery<UIDropdown, SettingsWidget>();
            for (auto [entity, dropdown, widget] : openQuery)
                anyDropdownOpen |= dropdown->isOpen;
        }
        if (!input.IsCapturing() && !anyDropdownOpen)
        {
            if (input.Tapped(UIAction::PrevTab)) data->tab = (data->tab + data->tabCount - 1) % data->tabCount;
            if (input.Tapped(UIAction::NextTab)) data->tab = (data->tab + 1) % data->tabCount;
            if (input.Tapped(UIAction::Back))
            {
                SaveAllSettings();
                CloseSettings();
            }
        }

        if (data->statusTimer > 0.0f)
        {
            data->statusTimer -= deltaTime;
            if (data->statusTimer <= 0.0f)
            {
                data->statusTimer = 0.0f;
                data->statusMessage.clear();
            }
        }

        auto visible = [data](SettingsWidget* w) -> bool
            {
                return w->vis == SettingsWidget::Vis::Always || w->tab == data->tab;
            };

        if (data->shownTab != data->tab)
        {
            data->shownTab = data->tab;
            if (UIScrollView* view = entityManager.GetComponent<UIScrollView>(data->rowsView))
                view->ScrollTo(0.0f, true);
        }

        // 1. Visibilidad
        auto elementQuery = entityManager.CreateQuery<UIElement, SettingsWidget>();
        for (auto [entity, element, widget] : elementQuery)
        {
            element->isVisible = visible(widget);
            element->layer = widget->normalLayer;   // el paso 3 puede subirla
        }

        // 2a. Botones (toggles y navegacion)
        // Un boton oculto pero interactuable seguiria capturando clics.
        auto usable = [&visible](SettingsWidget* w) { return visible(w) && (!w->enabled || w->enabled()); };
        auto buttonQuery = entityManager.CreateQuery<UIButton, SettingsWidget>();
        for (auto [entity, button, widget] : buttonQuery)
        {
            button->isInteractable = usable(widget);
            if (widget->readText) button->text = widget->readText();
        }

        // 2b. Textos estaticos y de solo lectura
        auto textQuery = entityManager.CreateQuery<UIText, SettingsWidget>();
        for (auto [entity, text, widget] : textQuery)
        {
            if (widget->readText) text->text = widget->readText();
        }

        // 2c. Sliders
        auto sliderQuery = entityManager.CreateQuery<UISlider, SettingsWidget>();
        for (auto [entity, slider, widget] : sliderQuery)
        {
            slider->isInteractable = usable(widget);

            // Durante el arrastre manda el raton, no RenderSettings.
            if (widget->readSlider && slider->state != SliderState::DRAGGING)
                slider->SetValue(widget->readSlider(), false);
        }

        // 3. Dropdowns
        UIDropdown* openThisFrame = nullptr;

        auto dropdownQuery = entityManager.CreateQuery<UIElement, UIDropdown, SettingsWidget>();
        for (auto [entity, element, dropdown, widget] : dropdownQuery)
        {
            const bool canUse = usable(widget);
            dropdown->isInteractable = canUse;

            // Al cambiar de pestana (o al quedar bloqueado) el popup no debe quedarse flotando.
            if (!canUse && dropdown->isOpen) dropdown->Close();

            if (dropdown->isOpen)
            {
                // Solo uno abierto: si hay varios, gana el que no era el
                // registrado como abierto (es decir, el que se acaba de abrir).
                if (openThisFrame)
                {
                    if (openThisFrame == m_openDropdown) { openThisFrame->Close(); openThisFrame = dropdown; }
                    else { dropdown->Close(); }
                }
                else
                {
                    openThisFrame = dropdown;
                }
            }

            // Sincronizar solo si esta cerrado: reescribir el indice mientras
            // esta abierto se comeria el resaltado del usuario.
            if (widget->readChoice && !dropdown->isOpen)
                dropdown->SelectIndex(widget->readChoice(), false);

            if (dropdown->isOpen) element->layer = data->popupLayer;
        }

        m_openDropdown = openThisFrame;

        // 4. Ayuda del ajuste senalado: el que esta bajo el raton (o abierto / arrastrandose) gana al que tiene el foco
        // de teclado o mando.
        std::string mouseHint, focusHint;
        auto hintQuery = entityManager.CreateQuery<UIElement, SettingsWidget>();
        for (auto [entity, element, widget] : hintQuery)
        {
            if (widget->hint.empty() || !visible(widget)) continue;

            bool pointed = false;
            if (const UIButton* b = entityManager.GetComponent<UIButton>(entity))
                pointed = b->state == ButtonState::HOVERED || b->state == ButtonState::PRESSED;
            else if (const UISlider* s = entityManager.GetComponent<UISlider>(entity))
                pointed = s->state == SliderState::HOVERED || s->state == SliderState::DRAGGING;
            else if (const UIDropdown* d = entityManager.GetComponent<UIDropdown>(entity))
                pointed = d->state == DropdownState::HOVERED || d->isOpen;

            if (pointed) mouseHint = widget->hint;
            else if (element->navFocused) focusHint = widget->hint;
        }
        data->hint = !mouseHint.empty() ? mouseHint : focusHint;
    }

private:
    UIDropdown* m_openDropdown = nullptr;
};

// Constructor del panel
class SettingsPanel
{
public:
    // Layout (coordenadas relativas al centro de pantalla; +y baja)
    static constexpr float PANEL_W = 940.0f;
    static constexpr float PANEL_H = 680.0f;

    static constexpr float TITLE_Y = -300.0f;
    static constexpr float TABS_Y = -252.0f;
    static constexpr float HINT_Y = -208.0f;
    static constexpr float FIRST_ROW_Y = -160.0f;
    static constexpr float ROW_H = 38.0f;
    static constexpr float FOOTER_Y = 280.0f;

    // Ventana de las filas: de media fila por encima de la primera hasta el mensaje de estado del pie (FOOTER_Y - 42,
    // 24 de alto). Lo que no cabe se desplaza con la rueda, la barra, RePag/AvPag o el stick derecho del mando.
    static constexpr float ROWS_TOP = FIRST_ROW_Y - ROW_H * 0.5f - 6.0f;
    static constexpr float ROWS_BOTTOM = FOOTER_Y - 42.0f - 16.0f;
    static constexpr float ROWS_W = PANEL_W - 16.0f;

    static constexpr float LABEL_X = -230.0f;
    static constexpr float LABEL_W = 380.0f;
    static constexpr float ROW_TEXT_H = 26.0f;

    static constexpr float SLIDER_X = 170.0f;
    static constexpr float SLIDER_W = 340.0f;
    static constexpr float SLIDER_H = 26.0f;

    static constexpr float DROPDOWN_X = 120.0f;
    static constexpr float DROPDOWN_W = 240.0f;
    static constexpr float DROPDOWN_H = 30.0f;

    static constexpr float TOGGLE_X = 120.0f;
    static constexpr float TOGGLE_W = 240.0f;
    static constexpr float TOGGLE_H = 30.0f;

    // Orden de las pestanas: primero las graficas basicas, luego sonido y controles, y lo mas tecnico al final.
    enum Tab
    {
        TAB_PANTALLA = 0,
        TAB_CALIDAD,
        TAB_SOMBRAS,
        TAB_EFECTOS,
        TAB_SONIDO,
        TAB_CONTROLES,
        TAB_AVANZADO,
        TAB_COUNT
    };

    static void Register(EntityManager& em)
    {
        em.RegisterComponentType<SettingsPanelData>();
        em.RegisterComponentType<SettingsWidget>();
    }

    // Construye el panel en el mundo del renderer de la escena de ajustes.
    static SettingsPanelData* Build(EntityManager& em,
        int baseLayer = 40,
        bool withBackground = false)
    {
        Entity dataEntity = em.CreateEntity();
        SettingsPanelData* data =
            em.AddComponent<SettingsPanelData>(dataEntity, SettingsPanelData{});
        data->popupLayer = baseLayer + 30;
        data->tabCount = TAB_COUNT;

        // Fondo opcional
        // Necesita una textura en disco. Si no tienes una, dejalo desactivado
        // y el panel se dibuja sobre el menu.
        if (withBackground)
        {
            Entity bg = em.CreateEntity();
            UIElement* el = em.AddComponent<UIElement>(bg, UIElement{});
            el->anchor = UIAnchor::CENTER;
            el->position = glm::vec2(0.0f, 0.0f);
            el->size = glm::vec2(PANEL_W, PANEL_H);
            el->pivot = glm::vec2(0.5f, 0.5f);
            el->isVisible = false;
            el->layer = baseLayer;

            UIImage* img = em.AddComponent<UIImage>(bg, UIImage{});
            img->texturePath = "ui_panel.png";

            Tag(em, bg, SettingsWidget::Vis::Always, 0, baseLayer);
        }

        BuildChrome(em, data, baseLayer);

        // Todo lo que se cree con Vis::Tab mientras s_rowsView este puesto entra en la zona con scroll (ver Tag).
        data->rowsView = BuildRowsView(em, baseLayer);
        s_rowsView = data->rowsView;
        BuildDisplayTab(em, data, baseLayer);
        BuildQualityTab(em, data, baseLayer);
        BuildShadowsTab(em, data, baseLayer);
        BuildEffectsTab(em, data, baseLayer);
        BuildSoundTab(em, data, baseLayer);
        BuildControlsTab(em, data, baseLayer);
        BuildAdvancedTab(em, data, baseLayer);
        s_rowsView = 0;

        BuildFooter(em, data, baseLayer);

        return data;
    }

private:
    inline static Entity s_rowsView = 0;

    // Zona con scroll de las filas. Capa por encima de las filas (baseLayer + 2) para que la barra quede delante.
    static Entity BuildRowsView(EntityManager& em, int baseLayer)
    {
        Entity e = em.CreateEntity();

        UIElement* el = em.AddComponent<UIElement>(e, UIElement{});
        el->anchor = UIAnchor::CENTER;
        el->position = glm::vec2(0.0f, (ROWS_TOP + ROWS_BOTTOM) * 0.5f);
        el->size = glm::vec2(ROWS_W, ROWS_BOTTOM - ROWS_TOP);
        el->pivot = glm::vec2(0.5f, 0.5f);
        el->isVisible = false;
        el->layer = baseLayer + 3;

        UIScrollView* view = em.AddComponent<UIScrollView>(e, UIScrollView{});
        view->contentPadding = 10.0f;

        Tag(em, e, SettingsWidget::Vis::Always, 0, baseLayer + 3);
        return e;
    }

    // Cabecera, pestanas y pie

    static void BuildChrome(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        // El boton que lleva a esta escena vive en el menu principal
        // (ver menu.hpp); aqui solo esta el de vuelta, en el pie.
        MakeText(em, glm::vec2(0.0f, TITLE_Y), glm::vec2(420.0f, 40.0f),
            baseLayer + 1, "Ajustes", 24.0f,
            SettingsWidget::Vis::Always, 0,
            nullptr, glm::vec4(1.0f), UITextAlign::CENTER);

        static const char* tabNames[TAB_COUNT] =
        { "Pantalla", "Calidad", "Sombras", "Efectos", "Sonido", "Controles", "Avanzado" };

        // Sized to fit whatever TAB_COUNT is, with a small margin either
        // side of the panel, instead of a fixed width that only fit 5 tabs.
        const float tabStep = std::min(174.0f, (PANEL_W - 40.0f) / static_cast<float>(TAB_COUNT));
        const float tabW = tabStep - 10.0f;
        const float tabStart = -((TAB_COUNT - 1) * tabStep) * 0.5f;

        for (int i = 0; i < TAB_COUNT; ++i)
        {
            const float x = tabStart + tabStep * i;
            const char* name = tabNames[i];

            MakeButton(em, glm::vec2(x, TABS_Y), glm::vec2(tabW, 32.0f),
                baseLayer + 2, name,
                [data, i]() { data->tab = i; },
                SettingsWidget::Vis::Always, 0,
                // La pestana activa se marca con corchetes.
                [data, i, name]() -> std::string
                {
                    return (data->tab == i)
                        ? std::string("[ ") + name + " ]"
                        : std::string(name);
                });
        }

        // Ayuda del ajuste senalado (SettingsPanelData::hint), entre las pestanas y las filas.
        MakeText(em, glm::vec2(0.0f, HINT_Y), glm::vec2(PANEL_W - 40.0f, 24.0f),
            baseLayer + 1, "", 14.0f,
            SettingsWidget::Vis::Always, 0,
            [data]() -> std::string
            {
                return data->hint.empty()
                    ? std::string("Pasa el ratón (o el foco del mando) por un ajuste para ver qué hace.")
                    : data->hint;
            },
            glm::vec4(0.80f, 0.86f, 0.95f, 1.0f), UITextAlign::CENTER);

        // Ya no hay aviso de "reinicia el juego": los cuatro ajustes
        // init-time se aplican llamando otra vez a RenderSystem::Init().
    }

    static void BuildFooter(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        // Confirmacion de lo que acaba de pasar, encima de los botones que la
        // provocan. Guardar escribe un fichero y restaurar solo mueve unos
        // sliders: sin esto, las dos acciones parecen no hacer nada.
        MakeText(em, glm::vec2(0.0f, FOOTER_Y - 42.0f), glm::vec2(760.0f, 24.0f),
            baseLayer + 1, "", 15.0f,
            SettingsWidget::Vis::Always, 0,
            [data]() { return data->statusMessage; },
            glm::vec4(0.55f, 1.0f, 0.70f, 1.0f),
            UITextAlign::CENTER);

        MakeButton(em, glm::vec2(-270.0f, FOOTER_Y), glm::vec2(250.0f, 36.0f),
            baseLayer + 2, "Restaurar gráficos",
            [data]()
            {
                RenderSettings& rs = RenderSettings::instance();
                // Vuelve a los valores de tabla del preset y borra
                // render_settings.cfg, para que el reset no resucite
                // en el siguiente arranque.
                rs.resetToPreset();
                data->pendingRenderReInit = true;
                data->SetStatus("Gráficos restaurados a la calidad " +
                    SettingsUI::FmtPreset(rs.getPreset()));
            },
            SettingsWidget::Vis::Always, 0);

        MakeButton(em, glm::vec2(0.0f, FOOTER_Y), glm::vec2(250.0f, 36.0f),
            baseLayer + 2, "Guardar cambios",
            [data]()
            {
                const bool ok = SaveAllSettings();
                data->SetStatus(ok
                    ? "Ajustes guardados"
                    : "No se pudo escribir la configuración");
            },
            SettingsWidget::Vis::Always, 0);

        MakeButton(em, glm::vec2(270.0f, FOOTER_Y), glm::vec2(250.0f, 36.0f),
            baseLayer + 2, "Volver al menú",
            []()
            {
                // Se guarda al salir: los cambios ya estaban aplicados
                // en vivo, asi que no hay nada que descartar y perderlos
                // al reiniciar solo seria una sorpresa desagradable.
                SaveAllSettings();
                CloseSettings();
            },
            SettingsWidget::Vis::Always, 0);
    }

    // La resolucion interna es distinta de la de la ventana (hay escalado).
    static bool RenderResolutionScaled(bool onlyBelow)
    {
        const AppWindow* window = ClientWindow::GetWindow();
        if (!window) return false;
        int renderW = 0, renderH = 0;
        RenderSettings::instance().computeRenderSize(window->getWidth(), window->getHeight(), renderW, renderH);
        if (onlyBelow) return renderW < window->getWidth() && renderH < window->getHeight();
        return renderW != window->getWidth() || renderH != window->getHeight();
    }

    // PANTALLA: ventana, ritmo de imagen y brillo. Lo primero que busca cualquier jugador.
    static void BuildDisplayTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        // Aplicado directamente sobre GLFW: el onClick corre en el hilo de
        // render (dentro de world.Update(), llamado desde Render() en
        // renderLoop()), asi que tocar la ventana aqui es seguro.
        Hint(em, AddChoice(em, data, baseLayer, TAB_PANTALLA, row++, "Modo de pantalla",
            { "Ventana", "Ventana sin bordes", "Pantalla completa" },
            []() { return static_cast<int>(RenderSettings::instance().getWindowMode()); },
            [](int idx)
            {
                const WindowMode mode = static_cast<WindowMode>(idx);
                RenderSettings::instance().setWindowMode(mode);
                if (AppWindow* window = ClientWindow::GetWindow())
                    window->setWindowMode(mode);
            }),
            "Sin bordes ocupa toda la pantalla y deja cambiar de programa al instante.");

        // Solo elegible en modo ventana: "Sin bordes" y "Pantalla completa" usan siempre la resolucion nativa del
        // monitor, y aqui se muestra esa (bloqueada). La ventana ya no se puede redimensionar a mano, este es el
        // unico sitio donde cambia su tamano.
        {
            const std::vector<std::pair<int, int>> resolutions = AppWindow::getAvailableResolutions();
            std::vector<std::string> names;
            for (const auto& r : resolutions)
                names.push_back(std::to_string(r.first) + " x " + std::to_string(r.second));

            const Entity windowRes = AddChoice(em, data, baseLayer, TAB_PANTALLA, row++, "Resolución",
                names,
                [resolutions]()
                {
                    const RenderSettings& rs = RenderSettings::instance();
                    int w = rs.getWindowWidth(), h = rs.getWindowHeight();
                    if (rs.getWindowMode() != WindowMode::Windowed)
                        AppWindow::getMonitorResolution(w, h);
                    return SettingsUI::IndexOfNearestResolution(resolutions, w, h);
                },
                [resolutions](int idx)
                {
                    if (idx < 0 || idx >= static_cast<int>(resolutions.size())) return;
                    const auto& r = resolutions[idx];
                    RenderSettings::instance().setWindowResolution(r.first, r.second);
                    if (AppWindow* window = ClientWindow::GetWindow())
                        window->setWindowedSize(r.first, r.second);
                });
            EnableWhen(em, windowRes, []() { return RenderSettings::instance().getWindowMode() == WindowMode::Windowed; });
            Hint(em, windowRes, "Solo en modo Ventana: en los otros modos se usa la resolución del monitor.");
        }

        // Puro ritmo del bucle de render (ver renderLoop() en client_window.hpp):
        // se aplica en el siguiente tick, sin reinit.
        // 0 = "Sin límite" (RenderSettings::isFPSUnlimited), la última opción.
        {
            static const std::vector<int> fpsOptions = { 30, 60, 90, 120, 144, 165, 240, 0 };
            std::vector<std::string> fpsNames = SettingsUI::IntOptionNames({ 30, 60, 90, 120, 144, 165, 240 }, " FPS");
            fpsNames.push_back("Sin límite");
            Hint(em, AddChoice(em, data, baseLayer, TAB_PANTALLA, row++, "Límite de FPS", fpsNames,
                []() {
                    const RenderSettings& rs = RenderSettings::instance();
                    if (rs.isFPSUnlimited()) return static_cast<int>(fpsOptions.size()) - 1;
                    return SettingsUI::IndexOfNearest({ 30, 60, 90, 120, 144, 165, 240 }, rs.getTargetFPS());
                },
                [](int index) {
                    if (index >= 0 && index < static_cast<int>(fpsOptions.size()))
                        RenderSettings::instance().setTargetFPS(fpsOptions[index]);
                }),
                "Imágenes por segundo como máximo. Ponlo a la frecuencia de tu monitor para ahorrar consumo y calor.");
        }

        // Activarla vuelve a atar el framerate al refresco del monitor,
        // por encima del pacer propio del "Límite de FPS" (ver renderLoop());
        // se deja apagada por defecto para que ese limite mande siempre.
        Hint(em, AddToggle(em, baseLayer, TAB_PANTALLA, row++, "Sincronización vertical (VSync)",
            []() { return RenderSettings::instance().getVsyncEnabled(); },
            [](bool v)
            {
                RenderSettings::instance().setVsyncEnabled(v);
                if (AppWindow* window = ClientWindow::GetWindow())
                    window->setVSync(v);
            }),
            "Evita que la imagen se vea partida, a cambio de un poco más de retraso en los controles.");

        // Exposicion del tonemapper, 1 = 100 %.
        Hint(em, AddPercentSlider(em, baseLayer, TAB_PANTALLA, row++, "Brillo",
            10.0f, 500.0f, 5.0f, 1.0f,
            []() { return RenderSettings::instance().getExposure(); },
            [](float v) { RenderSettings::instance().setExposure(v); }),
            "Luminosidad de la imagen. 100 % es la prevista.");

        Hint(em, AddSlider(em, baseLayer, TAB_PANTALLA, row++, "Gamma",
            1.0f, 3.0f, 0.05f, 2, "",
            []() { return RenderSettings::instance().getGamma(); },
            [](float v) { RenderSettings::instance().setGamma(v); }),
            "Más alto aclara las zonas oscuras, más bajo las oscurece. Lo estándar es 2,20.");

        Hint(em, AddToggle(em, baseLayer, TAB_PANTALLA, row++, "Mapeo de tonos cinematográfico",
            []() { return RenderSettings::instance().getFilmicEnabled(); },
            [](bool v) { RenderSettings::instance().setFilmicEnabled(v); }),
            "Suaviza las luces muy intensas como una cámara de cine, en vez de quemarlas a blanco.");
    }

    // CALIDAD: el nivel general y como se forma la imagen (resolucion, escalado, bordes).
    static void BuildQualityTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        Hint(em, AddChoice(em, data, baseLayer, TAB_CALIDAD, row++, "Preajuste de calidad",
            SettingsUI::PresetNames(),
            []() { return static_cast<int>(RenderSettings::instance().getPreset()); },
            [data](int idx)
            {
                // setPreset reescribe todos los campos via applyPreset();
                // el resto del panel se resincroniza en el frame siguiente.
                RenderSettings::instance().setPreset(static_cast<QualityPreset>(idx));
                // El preset toca de todo, incluidos MSAA, luces y
                // anisotropia, asi que hace falta el reinit completo.
                data->pendingRenderReInit = true;
            }),
            "Ajusta todo de una vez. Después puedes cambiar cualquier opción suelta.");

        // Altura de los render targets internos; el ancho sigue la proporcion de la ventana y la pasada final
        // escala la imagen al tamano de la ventana. Se aplica en el siguiente frame (RenderSystem::Resize), sin
        // reinit completo.
        {
            const std::vector<int> heights = { 0, 540, 720, 900, 1080, 1440, 2160 };
            Hint(em, AddChoice(em, data, baseLayer, TAB_CALIDAD, row++, "Resolución de renderizado",
                { "Nativa", "540p", "720p", "900p", "1080p", "1440p", "2160p (4K)" },
                [heights]() { return SettingsUI::IndexOfNearest(heights, RenderSettings::instance().getRenderHeight()); },
                [heights](int idx)
                {
                    if (idx >= 0 && idx < static_cast<int>(heights.size()))
                        RenderSettings::instance().setRenderHeight(heights[idx]);
                }),
                "Resolución a la que se dibuja el juego. Bajarla da muchos más FPS; luego se escala a la pantalla.");
        }

        // Filtro con el que la pasada final lleva la resolucion de render a la de la ventana. Solo elegible fuera de
        // la nativa (ahi no hay escalado). FSR y NIS solo suben resolucion: con una de render superior usan el
        // bilineal, y NIS tambien si la ventana es mas del doble que la de render (limite del SDK de NVIDIA).
        // Se aplica en el siguiente frame, sin reinit. El orden del menu no es el del enum (cuyos valores son los
        // guardados en render_settings.cfg), de ahi la tabla.
        {
            static const std::vector<UpscaleMode> modes = {
                UpscaleMode::Nearest, UpscaleMode::Bilinear, UpscaleMode::FSR1, UpscaleMode::NIS };
            const Entity upscaler = AddChoice(em, data, baseLayer, TAB_CALIDAD, row++, "Escalado de resolución",
                { "Vecino más cercano", "Bilineal", "AMD FSR 1.0", "NVIDIA NIS" },
                []()
                {
                    const auto it = std::find(modes.begin(), modes.end(), RenderSettings::instance().getUpscaleMode());
                    return it == modes.end() ? 1 : static_cast<int>(it - modes.begin());
                },
                [](int idx)
                {
                    if (idx >= 0 && idx < static_cast<int>(modes.size()))
                        RenderSettings::instance().setUpscaleMode(modes[idx]);
                });
            EnableWhen(em, upscaler, []() { return RenderResolutionScaled(false); });
            Hint(em, upscaler, "Cómo se agranda la imagen a la pantalla. FSR y NIS la recuperan más nítida. "
                "Solo si la resolución es menor.");

            // Un solo regulador para la nitidez del escalador elegido (RCAS de FSR o NVScaler de NIS): cada uno guarda
            // la suya, y este lee y escribe la del activo.
            const Entity upscaleSharpness = AddPercentSlider(em, baseLayer, TAB_CALIDAD, row++, "Nitidez (FSR / NIS)",
                0.0f, 100.0f, 5.0f, 1.0f,
                []()
                {
                    const RenderSettings& rs = RenderSettings::instance();
                    return rs.getUpscaleMode() == UpscaleMode::NIS ? rs.getNISSharpness() : rs.getFSRSharpness();
                },
                [](float v)
                {
                    RenderSettings& rs = RenderSettings::instance();
                    if (rs.getUpscaleMode() == UpscaleMode::NIS) rs.setNISSharpness(v);
                    else rs.setFSRSharpness(v);
                });
            EnableWhen(em, upscaleSharpness, []()
                {
                    const UpscaleMode mode = RenderSettings::instance().getUpscaleMode();
                    return (mode == UpscaleMode::FSR1 || mode == UpscaleMode::NIS) && RenderResolutionScaled(false);
                });
            Hint(em, upscaleSharpness, "Realce de bordes tras escalar con AMD FSR o NVIDIA NIS. Demasiado puede verse granulado.");

            // Con resolucion de render menor que la de ventana: escalar la escena antes del bloom y el tonemap
            // (RenderSettings::setPostAtOutputResolution), en vez de la imagen terminada.
            const Entity postAtOutput = AddToggle(em, baseLayer, TAB_CALIDAD, row++, "Posprocesado a resolución nativa",
                []() { return RenderSettings::instance().getPostAtOutputResolution(); },
                [](bool v) { RenderSettings::instance().setPostAtOutputResolution(v); });
            EnableWhen(em, postAtOutput, []() { return RenderResolutionScaled(true); });
            Hint(em, postAtOutput, "Bloom, color y desenfoque a la resolución de la pantalla: algo más nítido, algo más costoso.");
        }

        // Una sola tecnica a la vez (RenderSettings::AntiAliasing); cada preset elige la suya. Se aplica en el siguiente
        // frame: si cambia el numero de muestras, RenderSystem se reinicia solo. El orden es el del enum.
        Hint(em, AddChoice(em, data, baseLayer, TAB_CALIDAD, row++, "Antialiasing",
            { "Desactivado", "FXAA", "TAA", "MSAA 2x", "MSAA 4x", "MSAA 8x" },
            []() { return static_cast<int>(RenderSettings::instance().getAntiAliasing()); },
            [](int idx) { RenderSettings::instance().setAntiAliasing(static_cast<AntiAliasing>(idx)); }),
            "Suaviza los dientes de sierra. FXAA es el más barato, TAA el más limpio (recomendado) y MSAA el más costoso.");

        const Entity taaSharpness = AddPercentSlider(em, baseLayer, TAB_CALIDAD, row++, "Nitidez (TAA)",
            0.0f, 100.0f, 5.0f, 1.0f,
            []() { return RenderSettings::instance().getTaaSharpness(); },
            [](float v) { RenderSettings::instance().setTaaSharpness(v); });
        EnableWhen(em, taaSharpness, []() { return RenderSettings::instance().getTaaEnabled(); });
        Hint(em, taaSharpness, "Solo con TAA: compensa lo que suaviza. Súbelo si ves la imagen borrosa.");

        Hint(em, AddChoice(em, data, baseLayer, TAB_CALIDAD, row++, "Filtrado de texturas",
            { "Trilineal", "Anisotrópico 2x", "Anisotrópico 4x", "Anisotrópico 8x", "Anisotrópico 16x" },
            []() { return SettingsUI::IndexOfNearest({ 1, 2, 4, 8, 16 }, static_cast<int>(RenderSettings::instance().getAnisotropy())); },
            [data](int idx)
            {
                static const int values[] = { 1, 2, 4, 8, 16 };
                if (idx < 0 || idx >= 5) return;
                RenderSettings::instance().setAnisotropy(static_cast<float>(values[idx]));
                data->pendingRenderReInit = true;
            }),
            "Texturas nítidas en suelos y paredes vistos de lado. Cuesta muy poco.");
    }

    // SONIDO: cada slider lee/escribe directamente el volumen del canal (AudioManager::*ChannelVolume es el estado en
    // vivo); "Volumen general" es el canal MASTER, que AudioChannelManager::GetVolume multiplica sobre el resto.
    static void BuildSoundTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        auto addChannelSlider = [&](const std::string& label, AudioChannel channel)
            {
                AddSlider(em, baseLayer, TAB_SONIDO, row++, label,
                    0.0f, 100.0f, 1.0f, 0, "%",
                    [channel]() { return AudioManager::GetChannelVolume(channel) * 100.0f; },
                    [channel](float v) { AudioManager::SetChannelVolume(channel, v / 100.0f); });
            };

        addChannelSlider("Volumen general", AudioChannel::MASTER);
        addChannelSlider("Música", AudioChannel::MUSIC);
        addChannelSlider("Efectos", AudioChannel::SFX);
        addChannelSlider("Voz", AudioChannel::VOICE);
        addChannelSlider("Interfaz", AudioChannel::UI);

        // Como se reproduce el sonido 3D: HRTF binaural con auriculares, panorama con altavoces. Se aplica en el
        // siguiente tick del hilo de audio, reiniciando el dispositivo sin cortar lo que suena (AudioSystem::applyOutputMode).
        // El orden debe coincidir con enum class AudioOutputMode (es el valor guardado en audio_settings.cfg).
        AddChoice(em, data, baseLayer, TAB_SONIDO, row++, "Salida de audio",
            { "Automática", "Auriculares (3D)", "Altavoces estéreo", "Envolvente 5.1", "Envolvente 7.1" },
            []() { return static_cast<int>(AudioManager::GetOutputMode()); },
            [](int idx) { AudioManager::SetOutputMode(static_cast<AudioOutputMode>(idx)); });
    }

    // CONTROLES: una fila por accion reasignable (InputMap), con un boton por dispositivo. Al pulsarlo espera la
    // siguiente tecla (o boton / stick / gatillo del mando) y la asigna; si otra accion ya la usaba, se intercambian.
    // Esc o Back cancelan. Las acciones de la interfaz (navegar, aceptar, volver) son fijas y no salen aqui.
    static constexpr float BIND_KB_X = 90.0f;
    static constexpr float BIND_PAD_X = 330.0f;
    static constexpr float BIND_W = 220.0f;

    static void BuildControlsTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        // Cabecera: estado del mando y titulos de columna.
        MakeText(em, glm::vec2(LABEL_X, RowY(row)), glm::vec2(LABEL_W, ROW_TEXT_H),
            baseLayer + 1, "", 15.0f,
            SettingsWidget::Vis::Tab, TAB_CONTROLES,
            []() -> std::string
            {
                const char* name = Input::GetGamepadName();
                return name ? std::string("Mando: ") + name : std::string("Mando: no conectado");
            },
            glm::vec4(0.75f, 0.85f, 1.0f, 1.0f));
        MakeText(em, glm::vec2(BIND_KB_X, RowY(row)), glm::vec2(BIND_W, ROW_TEXT_H),
            baseLayer + 1, "Teclado", 16.0f, SettingsWidget::Vis::Tab, TAB_CONTROLES,
            nullptr, glm::vec4(1.0f), UITextAlign::CENTER);
        MakeText(em, glm::vec2(BIND_PAD_X, RowY(row)), glm::vec2(BIND_W, ROW_TEXT_H),
            baseLayer + 1, "Mando", 16.0f, SettingsWidget::Vis::Tab, TAB_CONTROLES,
            nullptr, glm::vec4(1.0f), UITextAlign::CENTER);
        ++row;

        for (int action : InputMap::Get().RebindableActions())
        {
            AddLabel(em, baseLayer, TAB_CONTROLES, row, InputMap::Get().GetLabel(action));
            AddBindingButton(em, baseLayer, row, action, BindingSlot::Keyboard, BIND_KB_X);
            AddBindingButton(em, baseLayer, row, action, BindingSlot::Gamepad, BIND_PAD_X);
            ++row;
        }

        AddSlider(em, baseLayer, TAB_CONTROLES, row++, "Zona muerta del stick",
            10.0f, 90.0f, 5.0f, 0, "%",
            []() { return InputMap::Get().GetStickDeadzone() * 100.0f; },
            [](float v) { InputMap::Get().SetStickDeadzone(v / 100.0f); });

        MakeButton(em, glm::vec2((BIND_KB_X + BIND_PAD_X) * 0.5f, RowY(row++)), glm::vec2(BIND_W, TOGGLE_H),
            baseLayer + 2, "Restaurar controles",
            [data]()
            {
                InputMap::Get().ResetBindingsToDefaults();
                data->SetStatus("Controles por defecto restaurados");
            },
            SettingsWidget::Vis::Tab, TAB_CONTROLES);
    }

    static void AddBindingButton(EntityManager& em, int baseLayer, int rowIndex,
        int action, BindingSlot slot, float x)
    {
        MakeButton(em, glm::vec2(x, RowY(rowIndex)), glm::vec2(BIND_W, TOGGLE_H),
            baseLayer + 2, "",
            [action, slot]() { InputMap::Get().BeginCapture(action, slot); },
            SettingsWidget::Vis::Tab, TAB_CONTROLES,
            [action, slot]() -> std::string
            {
                const InputMap& map = InputMap::Get();
                if (map.IsCapturing(action, slot))
                    return slot == BindingSlot::Keyboard ? "Pulsa una tecla..." : "Pulsa un botón...";
                return map.GetBinding(action, slot).DisplayName();
            });
    }

    // SOMBRAS. "Sol" es la luz direccional; "luces locales", las puntuales (disparos,
    // explosiones, lamparas).
    static void BuildShadowsTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        Hint(em, AddToggle(em, baseLayer, TAB_SOMBRAS, row++, "Sombras del sol",
            []() { return RenderSettings::instance().getDirShadowsEnabled(); },
            [](bool v) { RenderSettings::instance().setDirShadowsEnabled(v); }),
            "Sombras de la luz principal del escenario (el sol).");

        // Resolucion por cascada: 4 cascadas de 4096 ya ocupan lo que antes un unico mapa de 8192.
        const Entity dirQuality = AddTierChoice(em, data, baseLayer, TAB_SOMBRAS, row++, "Calidad de las sombras del sol",
            { 256, 512, 1024, 2048, 4096 },
            []() { return RenderSettings::instance().getDirShadowResolution(); },
            [data](int v)
            {
                RenderSettings::instance().setDirShadowResolution(v);
                data->pendingShadowReInit = true;
            });
        EnableWhen(em, dirQuality, []() { return RenderSettings::instance().getDirShadowsEnabled(); });
        Hint(em, dirQuality, "Bordes de las sombras más definidos y menos dentados. Usa memoria de vídeo.");

        // Un solo nivel para cascadas + distancia: por separado no le dicen nada a un jugador casual.
        const Entity dirDetail = AddChoice(em, data, baseLayer, TAB_SOMBRAS, row++, "Distancia de las sombras del sol",
            SettingsUI::TierNames(),
            []() { return RenderSettings::instance().getDirShadowDetail(); },
            [data](int index)
            {
                RenderSettings::instance().setDirShadowDetail(index);
                data->pendingShadowReInit = true;
            });
        EnableWhen(em, dirDetail, []() { return RenderSettings::instance().getDirShadowsEnabled(); });
        Hint(em, dirDetail, "Hasta qué distancia hay sombras y con cuánto detalle se ven las lejanas.");

        // Las de la luz direccional, muy cortas, donde dos cosas se tocan (Passes/ContactShadows.hpp).
        const Entity contact = AddToggle(em, baseLayer, TAB_SOMBRAS, row++, "Sombras de contacto",
            []() { return RenderSettings::instance().getContactShadowsEnabled(); },
            [](bool v) { RenderSettings::instance().setContactShadowsEnabled(v); });
        EnableWhen(em, contact, []() { return RenderSettings::instance().getDirShadowsEnabled(); });
        Hint(em, contact, "Pequeñas sombras finas justo donde los objetos tocan el suelo o entre sí.");

        // Separadas de las de la luz principal: las puntuales se calculan una vez por cara de cubemap y por luz, mucho
        // mas caras, asi que conviene poder bajarlas por separado.
        Hint(em, AddToggle(em, baseLayer, TAB_SOMBRAS, row++, "Sombras de luces locales",
            []() { return RenderSettings::instance().getPointShadowsEnabled(); },
            [](bool v) { RenderSettings::instance().setPointShadowsEnabled(v); }),
            "Sombras de disparos, explosiones y lámparas. Son las que más rendimiento cuestan.");

        const Entity pointQuality = AddTierChoice(em, data, baseLayer, TAB_SOMBRAS, row++, "Calidad de las sombras locales",
            { 128, 256, 512, 1024, 2048 },
            []() { return RenderSettings::instance().getShadowResolution(); },
            [data](int v)
            {
                RenderSettings::instance().setShadowResolution(v);
                data->pendingShadowReInit = true;
            });
        EnableWhen(em, pointQuality, []() { return RenderSettings::instance().getPointShadowsEnabled(); });
        Hint(em, pointQuality, "Bordes más definidos en las sombras de las luces locales.");

        const Entity shadowLights = AddTierChoice(em, data, baseLayer, TAB_SOMBRAS, row++, "Luces locales con sombra",
            { 1, 2, 4, 8, 16 },
            []() { return RenderSettings::instance().getMaxShadowLights(); },
            [data](int v)
            {
                RenderSettings::instance().setMaxShadowLights(v);
                data->pendingRenderReInit = true;
            });
        EnableWhen(em, shadowLights, []() { return RenderSettings::instance().getPointShadowsEnabled(); });
        Hint(em, shadowLights, "Cuántas luces locales pueden dar sombra a la vez (las más próximas primero).");
    }

    // EFECTOS
    static void BuildEffectsTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        // ---- Luz ----
        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Oclusión ambiental",
            []() { return RenderSettings::instance().getSSAOEnabled(); },
            [](bool v) { RenderSettings::instance().setSSAOEnabled(v); }),
            "Oscurece esquinas, grietas y huecos donde llega menos luz. Da profundidad a la escena.");

        // 100 % = la intensidad de los presets (1,5).
        const Entity aoIntensity = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad de la oclusión ambiental",
            30.0f, 250.0f, 5.0f, 1.5f,
            []() { return RenderSettings::instance().getSSAOIntensity(); },
            [](float v) { RenderSettings::instance().setSSAOIntensity(v); });
        EnableWhen(em, aoIntensity, []() { return RenderSettings::instance().getSSAOEnabled(); });
        Hint(em, aoIntensity, "Cuánto se oscurecen esos rincones. 100 % es lo previsto.");

        // Divisor de la resolucion de render (1, 2 o 4). Se aplica en el siguiente frame, sin reinit.
        const Entity aoQuality = AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Calidad de la oclusión ambiental",
            SettingsUI::ScreenSpaceQualityNames(),
            []() { return SettingsUI::IndexOfScreenSpaceScale(RenderSettings::instance().getSSAOResolutionScale()); },
            [](int idx) { RenderSettings::instance().setSSAOResolutionScale(SettingsUI::ScreenSpaceScaleAt(idx)); });
        EnableWhen(em, aoQuality, []() { return RenderSettings::instance().getSSAOEnabled(); });
        Hint(em, aoQuality, "Más alta, sombreado más fino; más baja, más FPS.");

        // Luz que rebota de unas superficies a otras (Passes/ScreenSpaceGI.hpp).
        Hint(em, AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Iluminación global",
            { "Desactivada", "Baja", "Media", "Alta" },
            []() { return RenderSettings::instance().getSSGIQuality(); },
            [](int idx) { RenderSettings::instance().setSSGIQuality(idx); }),
            "Luz que rebota en las superficies e ilumina y tiñe lo que tienen cerca. Efecto costoso.");

        const Entity ssgiIntensity = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad de la iluminación global",
            0.0f, 200.0f, 5.0f, 1.0f,
            []() { return RenderSettings::instance().getSSGIIntensity(); },
            [](float v) { RenderSettings::instance().setSSGIIntensity(v); });
        EnableWhen(em, ssgiIntensity, []() { return RenderSettings::instance().getSSGIQuality() > 0; });
        Hint(em, ssgiIntensity, "Cuánta luz aporta el rebote. 100 % es lo previsto.");

        // ---- Reflejos ----
        // Reflejos del cielo y del nivel (mapas de entorno / IBL) aunque SSR este apagado, y la luz ambiente que dan.
        // La calidad agrupa la resolucion de los mapas y las sondas del nivel; todo en runtime, se recaptura solo.
        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Reflejos del entorno",
            []() { return RenderSettings::instance().getEnvLightingEnabled(); },
            [](bool v) { RenderSettings::instance().setEnvLightingEnabled(v); }),
            "El cielo y el escenario reflejados en el metal y las superficies brillantes, y la luz ambiente que dan.");

        const Entity envIntensity = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad de los reflejos del entorno",
            0.0f, 200.0f, 5.0f, 1.0f,
            []() { return RenderSettings::instance().getEnvIntensity(); },
            [](float v) { RenderSettings::instance().setEnvIntensity(v); });
        EnableWhen(em, envIntensity, []() { return RenderSettings::instance().getEnvLightingEnabled(); });
        Hint(em, envIntensity, "Fuerza de esos reflejos y de la luz ambiente. 100 % es lo previsto.");

        const Entity envQuality = AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Calidad de los reflejos del entorno",
            SettingsUI::TierNames(),
            []() { return RenderSettings::instance().getEnvQuality(); },
            [](int idx) { RenderSettings::instance().setEnvQuality(idx); });
        EnableWhen(em, envQuality, []() { return RenderSettings::instance().getEnvLightingEnabled(); });
        Hint(em, envQuality, "Desde Medio también se refleja el propio escenario, no solo el cielo.");

        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Reflejos en espacio de pantalla",
            []() { return RenderSettings::instance().getSSREnabled(); },
            [](bool v) { RenderSettings::instance().setSSREnabled(v); }),
            "Reflejos exactos de lo que se ve en pantalla (naves, disparos) sobre el agua y superficies pulidas.");

        const Entity ssrIntensity = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad de los reflejos SSR",
            0.0f, 200.0f, 5.0f, 1.0f,
            []() { return RenderSettings::instance().getSSRIntensity(); },
            [](float v) { RenderSettings::instance().setSSRIntensity(v); });
        EnableWhen(em, ssrIntensity, []() { return RenderSettings::instance().getSSREnabled(); });
        Hint(em, ssrIntensity, "Fuerza de esos reflejos. 100 % es lo previsto.");

        const Entity ssrQuality = AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Calidad de los reflejos SSR",
            SettingsUI::ScreenSpaceQualityNames(),
            []() { return SettingsUI::IndexOfScreenSpaceScale(RenderSettings::instance().getSSRResolutionScale()); },
            [](int idx) { RenderSettings::instance().setSSRResolutionScale(SettingsUI::ScreenSpaceScaleAt(idx)); });
        EnableWhen(em, ssrQuality, []() { return RenderSettings::instance().getSSREnabled(); });
        Hint(em, ssrQuality, "Más alta, reflejos más definidos; más baja, más FPS.");

        // Como avanza cada rayo: a pasos fijos, o saltando el espacio vacio con la piramide de profundidad (Hi-Z).
        const Entity ssrTrace = AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Precisión de los reflejos SSR",
            { "Normal", "Alta" },
            []() { return RenderSettings::instance().getSSRHiZ() ? 1 : 0; },
            [](int idx) { RenderSettings::instance().setSSRHiZ(idx == 1); });
        EnableWhen(em, ssrTrace, []() { return RenderSettings::instance().getSSREnabled(); });
        Hint(em, ssrTrace, "Alta encuentra mejor los objetos lejanos y finos en el reflejo. Algo más costosa.");

        // ---- Atmosfera y camara ----
        // Solo hace algo en las escenas con niebla (VolumetricFogComponent).
        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Niebla volumétrica",
            []() { return RenderSettings::instance().getVolumetricsEnabled(); },
            [](bool v) { RenderSettings::instance().setVolumetricsEnabled(v); }),
            "Niebla y polvo que atrapan la luz: haces de luz y halos alrededor de las lámparas. Solo en mapas con niebla.");

        const Entity fogQuality = AddChoice(em, data, baseLayer, TAB_EFECTOS, row++, "Calidad de la niebla volumétrica",
            { "Baja", "Media", "Alta", "Ultra" },
            []() { return RenderSettings::instance().getVolumetricsQuality(); },
            [](int idx) { RenderSettings::instance().setVolumetricsQuality(idx); });
        EnableWhen(em, fogQuality, []() { return RenderSettings::instance().getVolumetricsEnabled(); });
        Hint(em, fogQuality, "Más alta, niebla más suave y sin escalones; más baja, más FPS.");

        // Rayos de sol nitidos: cada pixel recorre su rayo sobre el mapa de sombras.
        const Entity fogSharp = AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Rayos de luz de alta precisión",
            []() { return RenderSettings::instance().getVolumetricsSharpShadows(); },
            [](bool v) { RenderSettings::instance().setVolumetricsSharpShadows(v); });
        EnableWhen(em, fogSharp, []() { return RenderSettings::instance().getVolumetricsEnabled(); });
        Hint(em, fogSharp, "Bordes más limpios en los haces de luz del sol a través de la niebla. Algo más costoso.");

        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Bloom",
            []() { return RenderSettings::instance().getBloomEnabled(); },
            [](bool v) { RenderSettings::instance().setBloomEnabled(v); }),
            "Halo de luz alrededor de lo muy brillante: disparos, motores, láseres.");

        // 100 % = la intensidad de los presets (0,25).
        const Entity bloomStrength = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad del bloom",
            0.0f, 400.0f, 5.0f, 0.25f,
            []() { return RenderSettings::instance().getBloomStrength(); },
            [](float v) { RenderSettings::instance().setBloomStrength(v); });
        EnableWhen(em, bloomStrength, []() { return RenderSettings::instance().getBloomEnabled(); });
        Hint(em, bloomStrength, "Tamaño y fuerza de ese halo. 100 % es lo previsto.");

        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Desenfoque de movimiento",
            []() { return RenderSettings::instance().getMotionBlurEnabled(); },
            [](bool v) { RenderSettings::instance().setMotionBlurEnabled(v); }),
            "Estela borrosa en lo que se mueve rápido. Hay quien prefiere quitarlo para ver mejor.");

        // 100 % = la intensidad de los presets (0,5).
        const Entity blurStrength = AddPercentSlider(em, baseLayer, TAB_EFECTOS, row++, "Intensidad del desenfoque",
            0.0f, 300.0f, 10.0f, 0.5f,
            []() { return RenderSettings::instance().getMotionBlurStrength(); },
            [](float v) { RenderSettings::instance().setMotionBlurStrength(v); });
        EnableWhen(em, blurStrength, []() { return RenderSettings::instance().getMotionBlurEnabled(); });
        Hint(em, blurStrength, "Largo de la estela. 100 % es lo previsto.");

        // Imagenes proyectadas sobre las superficies (DecalComponent).
        Hint(em, AddToggle(em, baseLayer, TAB_EFECTOS, row++, "Calcomanías",
            []() { return RenderSettings::instance().getDecalsEnabled(); },
            [](bool v) { RenderSettings::instance().setDecalsEnabled(v); }),
            "Quemaduras, impactos y señales pintadas sobre el escenario.");
    }

    // AVANZADO: rendimiento fino y opciones tecnicas. Las de luces se aplican con un RenderSystem::Init().
    static void BuildAdvancedTab(EntityManager& em, SettingsPanelData* data, int baseLayer)
    {
        int row = 0;

        // Puramente runtime, sin reinit: DebugOverlaySystem lee el flag cada
        // frame directamente de RenderSettings.
        Hint(em, AddToggle(em, baseLayer, TAB_AVANZADO, row++, "Mostrar FPS y latencia",
            []() { return RenderSettings::instance().getDebugModeEnabled(); },
            [](bool v) { RenderSettings::instance().setDebugModeEnabled(v); }),
            "Muestra en pantalla las imágenes por segundo y el retraso de la conexión.");

        Hint(em, AddTierChoice(em, data, baseLayer, TAB_AVANZADO, row++, "Número máximo de luces",
            { 64, 128, 256, 512, 1024 },
            []() { return RenderSettings::instance().getMaxLights(); },
            [data](int v)
            {
                RenderSettings::instance().setMaxLights(v);
                data->pendingRenderReInit = true;
            }),
            "Cuántas luces pueden iluminar a la vez. Con muchos disparos y explosiones, más es mejor.");

        // No cambian la imagen, solo el rendimiento: no dibujar lo que tapan otros objetos, y usar la cola de computo de la
        // GPU a la vez que se dibujan las sombras (donde no la hay, la fila queda desactivada).
        Hint(em, AddToggle(em, baseLayer, TAB_AVANZADO, row++, "Descarte por oclusión",
            []() { return RenderSettings::instance().getOcclusionCullingEnabled(); },
            [](bool v) { RenderSettings::instance().setOcclusionCullingEnabled(v); }),
            "No dibuja lo que queda tapado detrás de otros objetos. Ayuda en mapas con muchas paredes.");

        const Entity asyncCompute = AddToggle(em, baseLayer, TAB_AVANZADO, row++, "Computación asíncrona",
            []() { return RenderSettings::instance().getAsyncComputeEnabled(); },
            [](bool v) { RenderSettings::instance().setAsyncComputeEnabled(v); });
        EnableWhen(em, asyncCompute, []() { return rhi::Get() && rhi::D().Info().asyncCompute; });
        Hint(em, asyncCompute, "Solo Vulkan: la GPU calcula efectos en paralelo al dibujado. Según la tarjeta gana algo o nada.");

        // API grafica. La ventana y todos los recursos se crean para ella al arrancar, asi que el cambio vale para el
        // siguiente arranque (si la elegida falla, el motor usa la otra).
        Hint(em, AddChoice(em, data, baseLayer, TAB_AVANZADO, row++, "API gráfica",
            { "Vulkan", "OpenGL" },
            []() { return RenderSettings::instance().getRenderBackend() == RenderSettings::kRendererOpenGL ? 1 : 0; },
            [](int idx)
            {
                RenderSettings::instance().setRenderBackend(idx == 1 ? RenderSettings::kRendererOpenGL : RenderSettings::kRendererVulkan);
            }),
            "Se aplica al reiniciar el juego. Prueba OpenGL si con Vulkan tienes fallos gráficos.");

        // Solo depuracion (no se guarda), y solo con --debug: las superficies muestran unicamente lo que aportan los
        // reflejos de entorno.
        if (DebugKeys::Enabled())
        {
            Hint(em, AddToggle(em, baseLayer, TAB_AVANZADO, row++, "[Debug] Solo reflejos del entorno",
                []() { return RenderSettings::instance().getEnvDebugView(); },
                [](bool v) { RenderSettings::instance().setEnvDebugView(v); }),
                "Depuración (--debug): las superficies muestran solo lo que aportan los reflejos del entorno.");
        }
    }

    // Filas

    static float RowY(int rowIndex)
    {
        return FIRST_ROW_Y + ROW_H * static_cast<float>(rowIndex);
    }

    static void AddLabel(EntityManager& em, int baseLayer, int tab, int rowIndex,
        const std::string& label)
    {
        MakeText(em, glm::vec2(LABEL_X, RowY(rowIndex)), glm::vec2(LABEL_W, ROW_TEXT_H),
            baseLayer + 1, label, 16.0f,
            SettingsWidget::Vis::Tab, tab);
    }

    // Solo se puede usar mientras `enabled` devuelva true (ver SettingsWidget::enabled).
    static void EnableWhen(EntityManager& em, Entity e, std::function<bool()> enabled)
    {
        if (SettingsWidget* w = em.GetComponent<SettingsWidget>(e)) w->enabled = std::move(enabled);
    }

    // Booleano: un boton cuyo texto sale del getter. Devuelve la entidad del boton.
    static Entity AddToggle(EntityManager& em, int baseLayer, int tab, int rowIndex,
        const std::string& label,
        std::function<bool()> get,
        std::function<void(bool)> set)
    {
        AddLabel(em, baseLayer, tab, rowIndex, label);

        std::function<bool()> getForClick = get;

        return MakeButton(em, glm::vec2(TOGGLE_X, RowY(rowIndex)), glm::vec2(TOGGLE_W, TOGGLE_H),
            baseLayer + 2, "",
            [getForClick, set]() { set(!getForClick()); },
            SettingsWidget::Vis::Tab, tab,
            [get]() { return SettingsUI::FmtBool(get()); });
    }

    // Float continuo o con paso. step = 0 deja el slider continuo. Devuelve la entidad del slider.
    static Entity AddSlider(EntityManager& em, int baseLayer, int tab, int rowIndex,
        const std::string& label,
        float mn, float mx, float step, int decimals,
        const std::string& suffix,
        std::function<float()> get,
        std::function<void(float)> set)
    {
        AddLabel(em, baseLayer, tab, rowIndex, label);

        Entity e = em.CreateEntity();

        UIElement* el = em.AddComponent<UIElement>(e, UIElement{});
        el->anchor = UIAnchor::CENTER;
        el->position = glm::vec2(SLIDER_X, RowY(rowIndex));
        el->size = glm::vec2(SLIDER_W, SLIDER_H);
        el->pivot = glm::vec2(0.5f, 0.5f);
        el->isVisible = false;
        el->layer = baseLayer + 2;

        UISlider* slider = em.AddComponent<UISlider>(e, UISlider(mn, mx, get()));
        slider->step = step;
        slider->showValue = true;
        slider->decimals = decimals;
        slider->valueSuffix = suffix;
        slider->fontSize = 14.0f;
        // El default del componente es negro; aqui el fondo es la escena.
        slider->textColor = glm::vec4(0.95f, 0.95f, 0.95f, 1.0f);
        slider->isInteractable = false;   // el sistema lo activa por pestana
        slider->onValueChanged = std::move(set);
        slider->SetValue(get(), false);   // re-snap con el step ya asignado

        Tag(em, e, SettingsWidget::Vis::Tab, tab, baseLayer + 2,
            nullptr, std::move(get), nullptr);
        return e;
    }

    // Slider en porcentaje sobre un valor de referencia: muestra valor / reference * 100 % (100 % = lo previsto), para
    // no ensenar al jugador multiplicadores crudos. minPct/maxPct/stepPct en porcentaje.
    static Entity AddPercentSlider(EntityManager& em, int baseLayer, int tab, int rowIndex,
        const std::string& label,
        float minPct, float maxPct, float stepPct, float reference,
        std::function<float()> get,
        std::function<void(float)> set)
    {
        return AddSlider(em, baseLayer, tab, rowIndex, label,
            minPct, maxPct, stepPct, 0, "%",
            [get, reference]() { return get() / reference * 100.0f; },
            [set, reference](float pct) { set(pct / 100.0f * reference); });
    }

    // Texto de ayuda del ajuste (SettingsWidget::hint). Devuelve la misma entidad.
    static Entity Hint(EntityManager& em, Entity e, const std::string& hint)
    {
        if (SettingsWidget* w = em.GetComponent<SettingsWidget>(e)) w->hint = hint;
        return e;
    }

    // Lista de opciones con nombre. getIndex/setIndex trabajan con indices. Devuelve la entidad del dropdown.
    static Entity AddChoice(EntityManager& em, SettingsPanelData* data,
        int baseLayer, int tab, int rowIndex,
        const std::string& label,
        const std::vector<std::string>& names,
        std::function<int()> getIndex,
        std::function<void(int)> setIndex)
    {
        AddLabel(em, baseLayer, tab, rowIndex, label);

        Entity e = em.CreateEntity();

        UIElement* el = em.AddComponent<UIElement>(e, UIElement{});
        el->anchor = UIAnchor::CENTER;
        el->position = glm::vec2(DROPDOWN_X, RowY(rowIndex));
        el->size = glm::vec2(DROPDOWN_W, DROPDOWN_H);
        el->pivot = glm::vec2(0.5f, 0.5f);
        el->isVisible = false;
        el->layer = baseLayer + 2;

        UIDropdown* dd = em.AddComponent<UIDropdown>(e, UIDropdown("Seleccionar..."));
        dd->SetOptions(names);
        dd->fontSize = 15.0f;
        dd->itemHeight = 26.0f;
        dd->maxVisibleItems = 6;
        dd->isInteractable = false;       // el sistema lo activa por pestana
        dd->SelectIndex(getIndex(), false);
        dd->onSelectionChanged =
            [setIndex](int index, const std::string&) { setIndex(index); };

        Tag(em, e, SettingsWidget::Vis::Tab, tab, baseLayer + 2,
            nullptr, nullptr, std::move(getIndex));
        return e;
    }

    // Lista de enteros. Traduce valor <-> indice, tolerando valores que no
    // esten en la lista (los presets escriben lo que quieren).
    static Entity AddIntChoice(EntityManager& em, SettingsPanelData* data,
        int baseLayer, int tab, int rowIndex,
        const std::string& label,
        const std::vector<int>& options,
        const std::string& suffix,
        std::function<int()> get,
        std::function<void(int)> set)
    {
        // Copia por valor: los lambdas viven mas que este ambito.
        const std::vector<int> opts = options;

        return AddChoice(em, data, baseLayer, tab, rowIndex, label,
            SettingsUI::IntOptionNames(opts, suffix),
            [opts, get]() { return SettingsUI::IndexOfNearest(opts, get()); },
            [opts, set](int index)
            {
                if (index >= 0 && index < static_cast<int>(opts.size()))
                    set(opts[index]);
            });
    }

    // Como AddIntChoice, pero con nombres de nivel (SettingsUI::TierNames()) en vez del numero crudo, para ajustes
    // que un jugador casual no entenderia ("2048", "256"). options debe tener el mismo tamano que TierNames().
    static Entity AddTierChoice(EntityManager& em, SettingsPanelData* data,
        int baseLayer, int tab, int rowIndex,
        const std::string& label,
        const std::vector<int>& options,
        std::function<int()> get,
        std::function<void(int)> set)
    {
        const std::vector<int> opts = options;

        return AddChoice(em, data, baseLayer, tab, rowIndex, label,
            SettingsUI::TierNames(),
            [opts, get]() { return SettingsUI::IndexOfNearest(opts, get()); },
            [opts, set](int index)
            {
                if (index >= 0 && index < static_cast<int>(opts.size()))
                    set(opts[index]);
            });
    }

    // Primitivas

    static void Tag(EntityManager& em, Entity e,
        SettingsWidget::Vis vis, int tab, int normalLayer,
        std::function<std::string()> readText = nullptr,
        std::function<float()> readSlider = nullptr,
        std::function<int()> readChoice = nullptr)
    {
        SettingsWidget* w = em.AddComponent<SettingsWidget>(e, SettingsWidget{});
        w->vis = vis;
        w->tab = tab;
        w->normalLayer = normalLayer;
        w->readText = std::move(readText);
        w->readSlider = std::move(readSlider);
        w->readChoice = std::move(readChoice);

        if (vis == SettingsWidget::Vis::Tab && s_rowsView != 0)
            UIScroll::Attach(em, e, s_rowsView);
    }

    static Entity MakeText(EntityManager& em,
        glm::vec2 center, glm::vec2 size, int layer,
        const std::string& initial, float fontSize,
        SettingsWidget::Vis vis, int tab,
        std::function<std::string()> read = nullptr,
        glm::vec4 color = glm::vec4(1.0f),
        UITextAlign align = UITextAlign::LEFT)
    {
        Entity e = em.CreateEntity();

        UIElement* el = em.AddComponent<UIElement>(e, UIElement{});
        el->anchor = UIAnchor::CENTER;
        el->position = center;
        el->size = size;
        el->pivot = glm::vec2(0.5f, 0.5f);
        el->isVisible = false;
        el->layer = layer;

        // UIText draws from the left edge of its rectangle unless told otherwise, so
        // anything that has to sit in the middle of `center` must ask for CENTER.
        UIText* txt = em.AddComponent<UIText>(e, UIText{});
        txt->text = initial;
        txt->fontSize = fontSize;
        txt->align = align;
        txt->SetColor(color.r, color.g, color.b, color.a);
        txt->SetFont("default");

        Tag(em, e, vis, tab, layer, std::move(read), nullptr, nullptr);
        return e;
    }

    static Entity MakeButton(EntityManager& em,
        glm::vec2 center, glm::vec2 size, int layer,
        const std::string& label,
        std::function<void()> onClick,
        SettingsWidget::Vis vis, int tab,
        std::function<std::string()> dynamicLabel = nullptr)
    {
        Entity e = em.CreateEntity();

        UIElement* el = em.AddComponent<UIElement>(e, UIElement{});
        el->anchor = UIAnchor::CENTER;
        el->position = center;
        el->size = size;
        el->pivot = glm::vec2(0.5f, 0.5f);
        el->isVisible = false;
        el->layer = layer;

        UIButton* btn = em.AddComponent<UIButton>(e);
        btn->text = label;
        btn->isInteractable = false;   // el sistema lo activa segun la pestana
        btn->onClick = std::move(onClick);

        Tag(em, e, vis, tab, layer, std::move(dynamicLabel), nullptr, nullptr);
        return e;
    }
};

// La escena, modelada sobre StartScreenGame. La logica esta vacia: los ajustes son estado local.

struct SettingsSceneState {
    int frameCount;
};

class SettingsScreenGame : public IECSGameLogic {
public:
    std::unique_ptr<IGameLogic> Clone() const override {
        return std::make_unique<SettingsScreenGame>();
    }

    InputBlob GenerateLocalInput() override {
        // El panel se maneja entero con el raton, via callbacks de UI.
        return MakeZeroInputBlob();
    }

    void GameState_To_ECSWorld(const GameStateBlob& state) override {
        // Nada que sincronizar: el panel vive solo en el renderer.
    }

    void ECSWorld_To_GameState(GameStateBlob& state) override {
        SettingsSceneState& s = *reinterpret_cast<SettingsSceneState*>(state.data);
        s.frameCount++;
        state.len = sizeof(SettingsSceneState);
    }

    bool CompareStates(const GameStateBlob& a, const GameStateBlob& b) const override {
        return std::memcmp(a.data, b.data, sizeof(SettingsSceneState)) == 0;
    }

    void InitECSLogic(GameStateBlob& state) override {
        SettingsSceneState* s = reinterpret_cast<SettingsSceneState*>(state.data);
        s->frameCount = 0;
        state.len = sizeof(SettingsSceneState);
    }

    void HashState(const GameStateBlob& state, uint8_t(&outHash)[SHA256_DIGEST_LENGTH]) const override {
        EVP_MD_CTX* ctx = EVP_MD_CTX_new();
        if (!ctx) throw std::runtime_error("Failed to create EVP_MD_CTX");

        if (1 != EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr)) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("EVP_DigestInit_ex failed");
        }

        // Sin datos que hashear: los ajustes no son estado de juego.

        unsigned int len = 0;
        if (1 != EVP_DigestFinal_ex(ctx, outHash, &len)) {
            EVP_MD_CTX_free(ctx);
            throw std::runtime_error("EVP_DigestFinal_ex failed");
        }

        EVP_MD_CTX_free(ctx);
    }

    void PrintState(const GameStateBlob& state) const override {
        SettingsSceneState s;
        std::memcpy(&s, state.data, sizeof(SettingsSceneState));
        printf("=== Settings Screen State ===\n");
        printf("Frame Count: %d\n", s.frameCount);
        printf("=============================\n");
    }
};

class SettingsScreenGameRenderer : public IECSGameRenderer {
public:
    void GameState_To_ECSWorld(const GameStateBlob& state) override {
        // El panel se refresca solo desde RenderSettings en SettingsPanelSystem.
    }

    void InitECSRenderer(const GameStateBlob& state, AppWindow* window) override {
        this->window = window;

        EntityManager& em = world.GetEntityManager();

        SettingsPanel::Register(em);

        // Camara ortografica, igual que la del menu.
        Entity camera = em.CreateEntity();
        Transform* camTrans = em.AddComponent<Transform>(camera, Transform{});
        camTrans->setPosition(glm::vec3(0.0f, 0.0f, 2.0f));
        Camera* camSettings = em.AddComponent<Camera>(camera, Camera{});
        camSettings->setOrthographic(-100.0f, 100.0f, -100.0f, 100.0f, 0.1f, 100.0f);
        camSettings->setTarget(glm::vec3(0.0f, 0.0f, 0.0f));
        camSettings->setUp(glm::vec3(0.0f, 1.0f, 0.0f));

        SettingsPanel::Build(em, 40 ,true);
        world.AddSystem(std::make_unique<SettingsPanelSystem>());

        // Esta escena no manda nada a la logica: los ajustes no son estado de
        // juego. Por eso no se asigna renderDataTransferToLogicCallback.
    }

    void Interpolate(const GameStateBlob& previousServerState,
        const GameStateBlob& currentServerState,
        const GameStateBlob& previousLocalState,
        const GameStateBlob& currentLocalState,
        GameStateBlob& renderState,
        float serverInterpolation,
        float localInterpolation) override {

        const SettingsSceneState& currServer =
            *reinterpret_cast<const SettingsSceneState*>(currentServerState.data);
        SettingsSceneState& rend = *reinterpret_cast<SettingsSceneState*>(renderState.data);
        rend = currServer;
    }

    ~SettingsScreenGameRenderer() override {
    }

private:
    AppWindow* window = nullptr;
};


#endif // SETTINGS_SCENE_HPP