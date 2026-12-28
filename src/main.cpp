#include <Geode/Geode.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/binding/LevelEditorLayer.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/web.hpp>
#include <matjson.hpp>
#include <algorithm>
#include <cctype>

using namespace geode::prelude;

static constexpr char const* ACCESS_CODE = "1033";

static constexpr char const* SYSTEM_PROMPT =
	"Eres un asistente que construye niveles de Geometry Dash. "
	"Devuelve SOLO JSON valido, sin markdown ni texto fuera del JSON. "
	"Formato exacto: {\"reply\": \"texto breve\", \"actions\": [ ... ]}. "
	"Acciones disponibles: "
	"{\"type\":\"place\",\"id\":1,\"count\":5,\"dx\":0,\"dy\":0} donde id 1=cubo, 8=pincho, 1329=moneda; "
	"{\"type\":\"clear\"} para vaciar el nivel. "
	"dx y dy son desplazamientos en unidades, 30 equivale a una celda, y count no pasa de 60. "
	"Usa solo esos tres ids. Si la orden no es de construccion, deja actions vacio y explica en reply.";

// ---------------------------------------------------------------- chat
class AIChatLayer : public CCLayer {
protected:
	WeakRef<LevelEditorLayer> m_editor;
	TextInput* m_input = nullptr;
	std::vector<CCLabelBMFont*> m_msgs;
	async::TaskHolder<web::WebResponse> m_task;
	bool m_pending = false;

	bool init(LevelEditorLayer* editor) {
		if (!CCLayer::init()) return false;
		m_editor = editor;

		auto win = CCDirector::sharedDirector()->getWinSize();

		auto bg = CCScale9Sprite::create("GJ_square01.png");
		bg->setContentSize({ 390.f, 320.f });
		bg->setPosition(ccp(win.width / 2, win.height / 2));
		this->addChild(bg);

		auto title = CCLabelBMFont::create("IA del Editor", "goldFont.fnt");
		title->setScale(0.65f);
		title->setPosition(ccp(win.width / 2, win.height / 2 + 138.f));
		this->addChild(title);

		auto closeBtn = CCMenuItemSpriteExtra::create(
			CCSprite::createWithSpriteFrameName("GJ_closeBtn_001.png"),
			this, menu_selector(AIChatLayer::onClose));
		auto closeMenu = CCMenu::create();
		closeMenu->addChild(closeBtn);
		closeMenu->setPosition(ccp(win.width / 2 - 182.f, win.height / 2 + 140.f));
		this->addChild(closeMenu, 5);

		m_input = TextInput::create(280.f, "Escribe una orden...");
		m_input->setPosition(ccp(win.width / 2 - 40.f, win.height / 2 - 150.f));
		m_input->setCallback([this](std::string const& t) { this->submit(t); });
		this->addChild(m_input, 5);

		auto sendBtn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Enviar"), this, menu_selector(AIChatLayer::onSend));
		auto sendMenu = CCMenu::create();
		sendMenu->addChild(sendBtn);
		sendMenu->setPosition(ccp(win.width / 2 + 150.f, win.height / 2 - 150.f));
		this->addChild(sendMenu, 5);

		this->setTouchEnabled(true);
		this->setKeypadEnabled(true);
		this->addMessage("IA", "Dime que construir. Con clave configurada uso el modelo real.");
		return true;
	}

public:
	static AIChatLayer* create(LevelEditorLayer* editor) {
		auto ret = new AIChatLayer();
		if (ret && ret->init(editor)) { ret->autorelease(); return ret; }
		CC_SAFE_DELETE(ret);
		return nullptr;
	}

	bool ccTouchBegan(CCTouch*, CCEvent*) override { return true; }
	void keyBackClicked() override { this->removeFromParent(); }
	void onClose(CCObject*) { this->removeFromParent(); }
	void onSend(CCObject*) { this->submit(m_input->getString()); }

	void addMessage(std::string const& who, std::string const& text) {
		auto line = CCLabelBMFont::create(fmt::format("{}: {}", who, text).c_str(), "chatFont.fnt");
		line->setAnchorPoint({ 0.f, 0.f });
		line->setScale(0.55f);
		line->setWidth(340.f);
		this->addChild(line, 3);
		m_msgs.push_back(line);
		while (m_msgs.size() > 6) {
			m_msgs.front()->removeFromParent();
			m_msgs.erase(m_msgs.begin());
		}
		this->layoutMessages();
	}

	void layoutMessages() {
		auto win = CCDirector::sharedDirector()->getWinSize();
		float y = win.height / 2 - 140.f;
		for (auto it = m_msgs.rbegin(); it != m_msgs.rend(); ++it) {
			(*it)->setPosition({ win.width / 2 - 175.f, y });
			y += (*it)->getScaledContentSize().height + 3.f;
		}
	}

	void submit(std::string const& raw) {
		auto text = utils::string::trim(raw);
		if (text.empty() || !m_editor.lock() || m_pending) return;
		m_input->setString("");
		this->addMessage("Tú", text);

		auto key = Mod::get()->getSettingValue<std::string>("api-key");
		if (key.empty()) {
			this->addMessage("IA", this->runLocal(utils::string::toLower(text)));
			return;
		}
		this->askAI(text);
	}

	// ------------------------------------------------------ petición
	void askAI(std::string const& prompt) {
		auto key = Mod::get()->getSettingValue<std::string>("api-key");
		auto url = Mod::get()->getSettingValue<std::string>("api-url");
		auto model = Mod::get()->getSettingValue<std::string>("model");

		auto messages = matjson::Value::array();
		messages.push(matjson::makeObject({ { "role", "system" }, { "content", SYSTEM_PROMPT } }));
		messages.push(matjson::makeObject({ { "role", "user" }, { "content", prompt } }));

		auto body = matjson::makeObject({
			{ "model", model },
			{ "messages", messages },
			{ "temperature", 0.3 },
			{ "response_format", matjson::makeObject({ { "type", "json_object" } }) },
		});

		m_pending = true;
		this->addMessage("IA", "Pensando...");

		m_task.spawn(
			web::WebRequest()
				.header("Authorization", "Bearer " + key)
				.header("Content-Type", "application/json")
				.bodyJSON(body)
				.timeout(45)
				.post(url)
				.send(),
			[this](web::WebResponse res) { this->onAIResponse(std::move(res)); }
		);
	}

	void onAIResponse(web::WebResponse res) {
		m_pending = false;

		if (!res.ok()) {
			this->addMessage("IA", fmt::format("Fallo HTTP {}. Revisa la clave y la URL.", res.code()));
			return;
		}
		auto json = res.json();
		if (!json) { this->addMessage("IA", "Respuesta ilegible."); return; }

		auto content = json.unwrap()["choices"][0]["message"]["content"].asString().unwrapOr("");
		if (content.empty()) { this->addMessage("IA", "Respuesta vacía."); return; }

		auto parsed = matjson::Value::parse(content);
		if (!parsed) {
			this->addMessage("IA", "No devolvió JSON. Prueba otro modelo.");
			return;
		}
		this->applyActions(parsed.unwrap());
	}

	// ------------------------------------------------------ ejecución
	void applyActions(matjson::Value const& root) {
		this->addMessage("IA", root["reply"].asString().unwrapOr("Hecho."));

		auto arr = root["actions"].asArray();
		if (!arr) return;

		for (auto const& action : arr.unwrap()) {
			auto type = action["type"].asString().unwrapOr("");
			if (type == "clear") {
				if (auto ed = m_editor.lock()) ed->removeAllObjects();
				continue;
			}
			if (type == "place") {
				this->place(
					action["id"].asInt().unwrapOr(1),
					std::clamp<int>(action["count"].asInt().unwrapOr(1), 1, 60),
					static_cast<float>(action["dx"].asDouble().unwrapOr(0.0)),
					static_cast<float>(action["dy"].asDouble().unwrapOr(0.0))
				);
			}
		}
	}

	void place(int objectID, int count, float dx, float dy) {
		auto ed = m_editor.lock();
		if (!ed) return;
		auto win = CCDirector::sharedDirector()->getWinSize();
		auto center = ed->m_objectLayer->convertToNodeSpace(
			ccp(win.width / 2, win.height / 2)) + ccp(dx, dy);
		for (int i = 0; i < count; i++)
			ed->createObject(objectID, center + ccp((i - count / 2) * 30.f, 0.f));
	}

	// ------------------------------------------------------ respaldo offline
	int countIn(std::string const& text, int fallback) {
		for (auto const& part : utils::string::split(text, " ")) {
			if (!part.empty() && std::all_of(part.begin(), part.end(),
					[](char c) { return std::isdigit((unsigned char)c); }))
				return std::clamp(std::stoi(part), 1, 60);
		}
		return fallback;
	}

	std::string runLocal(std::string const& text) {
		auto has = [&](char const* k) { return text.find(k) != std::string::npos; };
		if (has("borrar") || has("limpiar") || has("vaciar")) {
			if (auto ed = m_editor.lock()) ed->removeAllObjects();
			return "Nivel vaciado.";
		}
		if (has("cubo") || has("bloque")) { this->place(1, this->countIn(text, 5), 0.f, 0.f); return "Cubos colocados."; }
		if (has("pincho") || has("spike")) { this->place(8, this->countIn(text, 3), 0.f, 0.f); return "Pinchos colocados."; }
		if (has("moneda")) { this->place(1329, this->countIn(text, 1), 0.f, 0.f); return "Monedas colocadas."; }
		return "No te entendí. Configura una API Key para hablar libremente.";
	}
};

// ---------------------------------------------------------------- editor
class $modify(MyEditorUI, EditorUI) {
	Ref<TextInput> m_codeInput;
	Ref<FLAlertLayer> m_codeAlert;

	bool init(LevelEditorLayer* lel) {
		if (!EditorUI::init(lel)) return false;

		auto win = CCDirector::sharedDirector()->getWinSize();
		auto btn = CCMenuItemSpriteExtra::create(
			CCSprite::createWithSpriteFrameName("GJ_likeBtn_001.png"),
			this, menu_selector(MyEditorUI::onAIButton));
		auto menu = CCMenu::create();
		menu->addChild(btn);
		menu->setPosition(ccp(28.f, win.height / 2));
		menu->setID("ia-menu"_spr);
		this->addChild(menu, 100);
		return true;
	}

	void onAIButton(CCObject*) {
		auto alert = FLAlertLayer::create(nullptr, "Acceso", "Escribe el código:", "Cerrar", nullptr);
		alert->show();
		m_codeAlert = alert;

		auto input = TextInput::create(150.f, "Código");
		input->setFilter("0123456789");
		input->setMaxCharCount(4);
		input->setPosition({ 0.f, -30.f });
		alert->m_mainLayer->addChild(input);
		m_codeInput = input;

		auto goBtn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Entrar"), this, menu_selector(MyEditorUI::onCodeSubmit));
		auto goMenu = CCMenu::create();
		goMenu->addChild(goBtn);
		goMenu->setPosition({ 0.f, -62.f });
		alert->m_mainLayer->addChild(goMenu);
	}

	void onCodeSubmit(CCObject*) {
		if (!m_codeInput) return;
		if (m_codeInput->getString() != ACCESS_CODE) {
			Notification::create("Código incorrecto", NotificationIcon::Error)->show();
			return;
		}
		if (m_codeAlert) m_codeAlert->keyBackClicked();
		this->openChat();
	}

	void openChat() {
		if (!m_editorLayer) return;
		if (this->getChildByID("ia-chat"_spr)) return;
		auto chat = AIChatLayer::create(m_editorLayer);
		if (!chat) return;
		chat->setID("ia-chat"_spr);
		this->addChild(chat, 200);
	}
};
