#include "IdleState.h"
#include <algorithm>
#include <Core/Application.h>
#include <Statics/ApplicationStatics.h>
#include <Routines/MotionRoutine.h>
#include <Services/MotionService.h>
#include <Util/ServiceLocator.h>
#include "BBStateMachine.h"
#include "Enums.h"
#include "ListenState.h"
#include "ScenarioState.h"
#include "ScenarioRoutineMappings.h"
#include "Services/Com.h"
#include "RCState.h"
#include "Routines/RambleRoutine.h"
#include "Routines/ObserveRoutine.h"
#include "Routines/PersonRoutine.h"
#include "Routines/EventRoutines/BatteryEventRoutine.h"
#include "Routines/EventRoutines/GasEventRoutine.h"
#include "Routines/EventRoutines/IntruderEventRoutine.h"
#include "Routines/EventRoutines/ModuleEventRoutine.h"
#include "Routines/EventRoutines/PhoneConnEventRoutine.h"
#include "Routines/EventRoutines/PokeEventRoutine.h"
#include "Routines/EventRoutines/GasConfiguredEventRoutine.h"
#include "Routines/EventRoutines/SummonEventRoutine.h"
#include "Routines/WanderRoutine.h"
#include "Routines/ToasterFidgetRoutine.h"
#include "Routines/BreathRoutine.h"
#include "Audio/VoicePreset.h"
#include "Util/RobotConfig.h"

DEFINE_LOG(IdleState)

const std::vector<IdleState::RandomRoutineDef> IdleState::AnyPowerRandomRoutines = {
	{ &makeRoutine<RambleRoutine>, 3 },
	{ &makeRoutine<ObserveRoutine>, 1 },
	{ &makeRoutine<BreathRoutine>, 2 }, // Custom (NUIT): only while VOICE is VADER, see pickRandomRoutine
};

const std::vector<IdleState::RandomRoutineDef> IdleState::UnpluggedRandomRoutines = {
	{ &makeRoutine<WanderRoutine>, 2 },
	{ &makeRoutine<PersonRoutine>, 1 },
	{ &makeRoutine<ToasterFidgetRoutine>, 2 }, // Custom (NUIT): TALKIE TOASTER voice only, instead of Wander
};

const std::array<EventRoutineFactory, static_cast<uint8_t>(EventBag::EventType::COUNT)> IdleState::EventRoutines = {
	nullptr, // None
	nullptr, // IncomingCall
	&makeEventRoutine<BatteryEventRoutine>,
	nullptr, // Notification
	&makeEventRoutine<GasEventRoutine>,
	&makeEventRoutine<IntruderEventRoutine>,
	&makeEventRoutine<ModuleEventRoutine>,
	&makeEventRoutine<ModuleEventRoutine>,
	&makeEventRoutine<GasConfiguredEventRoutine>,
	&makeEventRoutine<PhoneConnEventRoutine>,
	&makeEventRoutine<SummonEventRoutine>,
	nullptr, // Scenario
};

IdleState::IdleState(BBStateMachine* sm) : State(sm){
	if(ServiceLocator::SettingsInstance){
		applyActivityMode(ServiceLocator::SettingsInstance->get().activityMode);
	}

	if(activityMode == ActivityMode::Off){
		nextRandomRoutineTime = UINT64_MAX;
	} else{
		nextRandomRoutineTime = millis() + minRandomDelay;
	}

	// Custom (NUIT): keep the talk countdown across interactions; if it ran out meanwhile, talk a minute from now
	if(savedTalkTime != 0 && savedTalkMode == activityMode && savedTalkToaster == isToasterTalk() && activityMode != ActivityMode::Off){
		nextTalkTime = std::max<uint64_t>(savedTalkTime, millis() + MinuteMs);
		savedTalkTime = nextTalkTime;
	} else{
		rescheduleTalk();
	}

	const Application* app = ApplicationStatics::getApplication();
	eventBag = app->getService<EventBag>();
	if(eventBag == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "EventBag service missing in constructor");
		return;
	}

	ISRButtonInput* buttonInput = app->getService<ISRButtonInput>();
	if(buttonInput == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "ButtonInput service missing in constructor");
		return;
	}

	sm->bindState(buttonInput->OnButtonEvent, this, &IdleState::onButtonEvent);

	com = app->getService<Com>();
	if(com == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "Com service missing in constructor");
		return;
	}

	sm->bindState(com->OnCommand, this, &IdleState::onCommand);
	sm->bindState(com->OnRCData, this, &IdleState::onRCData);
	sm->bindState(com->OnSettings, this, &IdleState::onSettings);

	auto motionService = app->getService<MotionService>();
	if(motionService == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "MotionService missing in constructor");
		return;
	}

	motionService->enable();

	// Motion and Poke are not queued in the EventBag; they are handled the instant they arrive,
	// dropped while a routine is running, and dropped for StaleEventWindow after a routine ends
	// (events broadcast during a blocking routine are drained right after it retires - see
	// endActiveRoutine). Both callbacks run on the StateMachine thread.
	sm->bindState(motionService->onMotion, this, &IdleState::onMotion);

	if(!eventBag->probe()){
		com->sendData(BB::State::Idle, BB::Action::Idle::None);
	}
}

IdleState::~IdleState(){
	// The active routine and event bindings are torn down by BBStateMachine::destroyState().
	const Application* app = ApplicationStatics::getApplication();

	if(MotionService* motionService = app->getService<MotionService>()){
		motionService->disable();
	}
}

void IdleState::tick(float deltaTime){
	if(sm->isTransitionPending()){
		return;
	}

	if(eventBag == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "Event Bag is nullptr.");
		return;
	}

	const bool eventPending = eventBag->probe();

	// A running random routine yields to a pending event so the event is handled now.
	if(sm->getActiveRoutine() != nullptr && shouldYieldToEvent(eventPending)){
		endActiveRoutine();
	}

	// Start a new routine if nothing is active. Pending events take priority over random routines.
	if(sm->getActiveRoutine() == nullptr){
		if(eventPending){
			startEventRoutine(eventBag->pop());
		} else{
			maybeStartRandomRoutine();
		}
	}

	// Tick whatever is active now - including a routine created during this same tick -
	// and retire it the moment it reports completion.
	if(Routine* routine = sm->getActiveRoutine()){
		lastTickingState = routine->tick(deltaTime);

		if(lastTickingState == Routine::TickingState::Done){
			endActiveRoutine();
		}
	}
}

bool IdleState::shouldYieldToEvent(bool eventPending) const{
	// Only random (non-event) routines yield; an active EventRoutine runs to completion.
	const Routine* routine = sm->getActiveRoutine();
	return routine != nullptr && !routine->isEventRoutine() && eventPending;
}

void IdleState::endActiveRoutine(){
	sm->endRoutine();

	// Poke/Motion events broadcast while the routine blocked this thread sit in their CMF callQueues
	// and get drained on the very next scanEvents pass, where the canStartInstantRoutine() guard would
	// let the first one through. They arrive within ~1ms of this point; anything handled inside the
	// window is stale and dropped.
	instantEventCutoff = millis() + StaleEventWindow;

	lastTickingState = Routine::TickingState::None;

	com->sendData(BB::State::Idle, BB::Action::Idle::None);
}

void IdleState::startEventRoutine(const EventBag::EventData& data){
	if(data.type == EventBag::EventType::Scenario){
		startScenario(data);
		return;
	}

	// Some event types (e.g. IncomingCall, Notification) have no routine mapped. Drop them instead of constructing a null routine.
	const EventRoutineFactory factory = EventRoutines[static_cast<uint8_t>(data.type)];
	if(factory == nullptr){
		CMF_LOG(IdleState, LogLevel::Warning, "No EventRoutine mapped for event type %u", static_cast<uint8_t>(data.type));
		com->sendData(BB::State::Idle, BB::Action::Idle::None);
		rescheduleRandomRoutine();
		return;
	}

	// Each routine is implemented to take only one parameter of type EventBag::EventData, that it then interprets in its own way.
	sm->startEventRoutine(factory, data);

	rescheduleRandomRoutine();
}

void IdleState::startScenario(const EventBag::EventData& data){
	const EventBag::ScenarioEventData* scenarioEvent = std::get_if<EventBag::ScenarioEventData>(&data.payload);
	if(scenarioEvent == nullptr || !ServiceLocator::ScenarioRoutineServiceInstance){
		CMF_LOG(IdleState, LogLevel::Error, "Scenario event missing payload or ScenarioRoutineService");
		com->sendData(BB::State::Idle, BB::Action::Idle::None);
		rescheduleRandomRoutine();
		return;
	}

	const RoutineFactory factory = routineForScenario({ scenarioEvent->scenario, scenarioEvent->data });
	if(factory == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "No routine mapped for scenario %d", static_cast<int>(scenarioEvent->scenario));
		com->sendData(BB::State::Idle, BB::Action::Idle::None);
		rescheduleRandomRoutine();
		return;
	}

	ServiceLocator::ScenarioRoutineServiceInstance->setRoutineFactory(factory);
	sm->transitionTo<ScenarioState>();
}

void IdleState::maybeStartRandomRoutine(){
	if(AnyPowerRandomRoutines.empty() && UnpluggedRandomRoutines.empty()){
		rescheduleRandomRoutine();
		return;
	}

	// While the button is held, suppress new random routines so none start before the transition to ListenState commits on release.
	if(buttonHeld){
		return;
	}

	if(activityMode == ActivityMode::Off){
		return;
	}

	// Custom (NUIT): talking routines have their own timer; when both are due, the talk goes first.
	const bool talk = millis() >= nextTalkTime;
	if(!talk && millis() < nextRandomRoutineTime){
		return;
	}

	// Custom (NUIT): night mode - no idle comments, wandering or breathing
	if(RobotConfig::night){
		if(talk) rescheduleTalk();
		else rescheduleRandomRoutine();
		return;
	}

	RoutineFactory nextRandomRoutine = pickRandomRoutine(talk);
	if(nextRandomRoutine != nullptr){
		sm->startRoutine(nextRandomRoutine);
	}

	if(talk) rescheduleTalk();
	else rescheduleRandomRoutine();
}

bool IdleState::isTalkRoutine(RoutineFactory routine){
	return routine == &makeRoutine<RambleRoutine> || routine == &makeRoutine<ObserveRoutine> || routine == &makeRoutine<PersonRoutine>;
}

bool IdleState::isToasterTalk() const{
	return Voice::user == VoicePreset::Toaster && activityMode == ActivityMode::Hyper;
}

RoutineFactory IdleState::pickRandomRoutine(bool talk) const{
	bool unplugged = true;
	if(BaseBoard* baseBoard = ApplicationStatics::getApplication()->getService<BaseBoard>()){
		unplugged = baseBoard->getChargingState() == ChargingState::Unplugged;
	}

	// Custom (NUIT): the TALKIE TOASTER voice twitches on the spot instead of wandering; every other voice wanders and
	// never twitches. With ROAMING OFF neither of them moves. The breath is an idle "comment" only with the VADER voice.
	// The highest activity level in the TOASTER voice is the full toaster: it talks, and only the toaster (no object
	// descriptions or face greetings in between). talk picks from the talking routines, otherwise from the silent ones.
	const bool toasterVoice = Voice::user == VoicePreset::Toaster;
	const bool toasterTalk = isToasterTalk();
	const auto usable = [toasterVoice, toasterTalk, talk](const RandomRoutineDef& def){
		if(isTalkRoutine(def.routine) != talk) return false;
		if(def.routine == &makeRoutine<ToasterFidgetRoutine>) return toasterVoice && RobotConfig::roaming;
		if(def.routine == &makeRoutine<WanderRoutine> && (!RobotConfig::roaming || toasterVoice)) return false;
		if(toasterTalk && (def.routine == &makeRoutine<ObserveRoutine> || def.routine == &makeRoutine<PersonRoutine>)) return false;
		return def.routine != &makeRoutine<BreathRoutine> || Voice::user == VoicePreset::Vader;
	};
	const auto weightOf = [](const RandomRoutineDef& def) -> size_t{
		return def.weight;
	};

	size_t weightSum = 0;
	for(const RandomRoutineDef& routineDef : AnyPowerRandomRoutines){
		if(usable(routineDef)) weightSum += weightOf(routineDef);
	}
	if(unplugged){
		for(const RandomRoutineDef& routineDef : UnpluggedRandomRoutines){
			if(usable(routineDef)) weightSum += weightOf(routineDef);
		}
	}

	if(weightSum == 0) return nullptr;

	// rand() % (weightSum + 1) with <= gave the first usable routine one extra slot, skewing the weights
	const size_t random = rand() % weightSum;

	size_t sum = 0;
	for(const RandomRoutineDef& routineDef : AnyPowerRandomRoutines){
		if(routineDef.weight == 0 || !usable(routineDef)){
			continue;
		}

		sum += weightOf(routineDef);

		if(random < sum){
			return routineDef.routine;
		}
	}

	if(!unplugged){
		return nullptr;
	}

	for(const RandomRoutineDef& routineDef : UnpluggedRandomRoutines){
		if(routineDef.weight == 0 || !usable(routineDef)){
			continue;
		}

		sum += weightOf(routineDef);

		if(random < sum){
			return routineDef.routine;
		}
	}

	return nullptr;
}

void IdleState::rescheduleRandomRoutine(){
	if(activityMode == ActivityMode::Off){
		nextRandomRoutineTime = UINT64_MAX;
		return;
	}

	// Custom (NUIT): in the full toaster the silent pool is only the fidget; it twitches at the ACTIVE pace, not every few seconds.
	TickType_t minDelay = minRandomDelay;
	TickType_t maxDelay = maxRandomDelay;
	if(isToasterTalk()){
		minDelay = 1 * MinuteMs;
		maxDelay = 5 * MinuteMs;
	}

	nextRandomRoutineTime = millis() + (rand() % (maxDelay - minDelay) + minDelay);
}

void IdleState::rescheduleTalk(){
	savedTalkMode = activityMode;
	savedTalkToaster = isToasterTalk();

	if(activityMode == ActivityMode::Off){
		nextTalkTime = UINT64_MAX;
		savedTalkTime = 0;
		return;
	}

	// Custom (NUIT): the full toaster talks every 2-5 min, the other levels use applyActivityMode's talk delays.
	TickType_t minDelay = minTalkDelay;
	TickType_t maxDelay = maxTalkDelay;
	if(isToasterTalk()){
		minDelay = 2 * MinuteMs;
		maxDelay = 5 * MinuteMs;
	}

	nextTalkTime = millis() + (rand() % (maxDelay - minDelay) + minDelay);
	savedTalkTime = nextTalkTime;
}

void IdleState::applyActivityMode(ActivityMode mode){
	activityMode = mode;

	switch(mode){
		case ActivityMode::Off:
			minRandomDelay = 0;
			maxRandomDelay = 0;
			minTalkDelay = 0;
			maxTalkDelay = 0;
			break;
		case ActivityMode::Chill:
			minRandomDelay = 5 * MinuteMs;
			maxRandomDelay = 10 * MinuteMs;
			minTalkDelay = 2 * HourMs;
			maxTalkDelay = 5 * HourMs;
			break;
		case ActivityMode::Hyper:
			minRandomDelay = MinuteMs / 4;
			maxRandomDelay = 1 * MinuteMs;
			minTalkDelay = 5 * MinuteMs;
			maxTalkDelay = 15 * MinuteMs;
			break;
		case ActivityMode::Active:
		default:
			activityMode = ActivityMode::Active;
			minRandomDelay = 1 * MinuteMs;
			maxRandomDelay = 5 * MinuteMs;
			minTalkDelay = 15 * MinuteMs;
			maxTalkDelay = 45 * MinuteMs;
			break;
	}
}

void IdleState::onSettings(const SettingsData& data){
	if(data.activityMode == activityMode && savedTalkToaster == isToasterTalk()){
		return;
	}

	applyActivityMode(data.activityMode);
	rescheduleRandomRoutine();
	rescheduleTalk();
}

int64_t IdleState::getDynamicTickInterval() const{
	if(eventBag == nullptr){
		CMF_LOG(IdleState, LogLevel::Error, "Event Bag is nullptr.");
		return -1;
	}

	if(eventBag->probe()){
		return 0;
	}

	if(sm->getActiveRoutine() != nullptr){
		if(lastTickingState == Routine::TickingState::Continue){
			return 0;
		}

		// Block: sleep until the awaited event wakes the tick thread.
		if(lastTickingState == Routine::TickingState::Block){
			return portMAX_DELAY;
		}
	}

	if(activityMode == ActivityMode::Off){
		return portMAX_DELAY;
	}

	const uint64_t next = std::min(nextRandomRoutineTime, nextTalkTime);
	if(millis() >= next){
		return 0;
	}

	return next - millis();
}

void IdleState::onCommand(Ctrl::Command cmd){
	if(cmd == Ctrl::Command::Listen){
		sm->transitionTo<ListenState>();
		return;
	}

	if(cmd == Ctrl::Command::Poke && millis() >= instantEventCutoff && canStartInstantRoutine()){
		sm->startRoutine<PokeEventRoutine>();
	}
}

void IdleState::onMotion(MotionType type){
	if(millis() >= instantEventCutoff && canStartInstantRoutine()){
		sm->startRoutine<MotionRoutine>(type);
	}
}

bool IdleState::canStartInstantRoutine() const{
	return sm->getActiveRoutine() == nullptr && !sm->isTransitionPending();
}

void IdleState::onRCData(const RCData& data){
	if(ServiceLocator::ControllerStateInstance){
		ServiceLocator::ControllerStateInstance->updateRCData(data);
	}

	sm->transitionTo<RCState>();
	return;
}

void IdleState::onButtonEvent(int button, ISRButtonInput::Action action){
	if(button != static_cast<int>(Button::Power)){
		return;
	}

	if(action == ISRButtonInput::Action::Press){
		buttonHeld = true;
		lastBtnPressTime = millis();
		return;
	}

	buttonHeld = false;

	if(millis() - lastBtnPressTime > MaximumBtnHoldForTransition){
		return;
	}

	sm->transitionTo<ListenState>();
}
