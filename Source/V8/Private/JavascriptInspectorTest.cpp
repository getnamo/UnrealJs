// Automation test for the devtools inspector's log relay: engine log lines logged on other threads
// reach the JS console from the game thread, never by running V8 on the thread that logged them or
// on UE's log thread (that raced the game thread's scripts and crashed in FInspector::Serialize).
// Run headless: Automation RunTests UnrealJS.V8.InspectorLogRelay;Quit

#include "CoreMinimal.h"
#include "Misc/AutomationTest.h"
#include "Async/Async.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "JavascriptIsolate.h"
#include "JavascriptContext.h"
#include <atomic>

#if WITH_DEV_AUTOMATION_TESTS

DEFINE_LOG_CATEGORY_STATIC(LogUnrealJsInspectorTest, Log, All);

namespace JavascriptInspectorTest
{
	/** A context with an inspector. Lives across frames (the relay runs on a ticker), so both are rooted. */
	struct FInspectorEnv
	{
		UJavascriptIsolate* Isolate = nullptr;
		UJavascriptContext* Context = nullptr;

		FInspectorEnv()
		{
			Isolate = NewObject<UJavascriptIsolate>(GetTransientPackage());
			Isolate->AddToRoot();
			TMap<FString, FString> Features = UJavascriptIsolate::DefaultIsolateFeatures();
			Isolate->Init(GIsEditor, Features);
			Context = Isolate->CreateContext();
			Context->AddToRoot();
		}

		~FInspectorEnv()
		{
			Teardown();
		}

		void Teardown()
		{
			if (Context)
			{
				Context->RemoveFromRoot();
				Context = nullptr;
			}
			if (Isolate)
			{
				// Dispose the isolate (and its inspector) now: isolates left for a later GC add up
				Isolate->RemoveFromRoot();
				Isolate = nullptr;
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			}
		}

		FString Run(const FString& Script)
		{
			return Context ? Context->RunScript(Script, false) : FString();
		}
	};
}

using namespace JavascriptInspectorTest;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUnrealJsInspectorLogRelayTest, "UnrealJS.V8.InspectorLogRelay",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FUnrealJsInspectorLogRelayTest::RunTest(const FString& Parameters)
{
	TSharedRef<FInspectorEnv> Env = MakeShared<FInspectorEnv>();
	if (!TestNotNull(TEXT("Context"), Env->Context))
	{
		return false;
	}

	// Not the devtools default port, so a running editor's inspector does not collide. The relay works
	// even if the port is taken.
	Env->Context->CreateInspector(19229);
	if (!TestTrue(TEXT("Inspector created"), Env->Context->IsDebugContext()))
	{
		return false;
	}

	// Count the probe lines the inspector relays to the console; pass everything else through
	Env->Run(TEXT(
		"globalThis.relay = { lines: 0 };"
		"for (const m of ['$log', 'info', '$warn', '$error']) {"
		"  const o = console[m];"
		"  console[m] = function (s, ...rest) { if (String(s).includes('InspectorRelayProbe')) { relay.lines++; } else { return o.call(console, s, ...rest); } };"
		"}"));

	// Log from several threads while the game thread keeps V8 busy
	constexpr int32 NumThreads = 4;
	constexpr int32 LinesPerThread = 100;
	std::atomic<int32> Running{ NumThreads };
	TArray<TFuture<void>> Loggers;
	for (int32 ThreadIndex = 0; ThreadIndex < NumThreads; ++ThreadIndex)
	{
		Loggers.Add(Async(EAsyncExecution::Thread, [ThreadIndex, &Running]()
		{
			for (int32 Line = 0; Line < LinesPerThread; ++Line)
			{
				UE_LOG(LogUnrealJsInspectorTest, Log, TEXT("InspectorRelayProbe %d.%d"), ThreadIndex, Line);
				if (Line % 10 == 0)
				{
					FPlatformProcess::Sleep(0.001f);
				}
			}
			--Running;
		}));
	}
	int32 ScriptRuns = 0;
	while (Running.load() > 0)
	{
		Env->Run(TEXT("(function () { let s = 0; const a = []; for (let i = 0; i < 2000; i++) { s += Math.sqrt(i); a.push({ i, s }); } return a.length; })()"));
		++ScriptRuns;
	}
	for (TFuture<void>& Logger : Loggers)
	{
		Logger.Wait();
	}
	AddInfo(FString::Printf(TEXT("%d script runs while %d lines were logged"), ScriptRuns, NumThreads * LinesPerThread));

	// Nothing reaches V8 until the game thread ticks the inspector
	TestEqual(TEXT("No line relayed outside the inspector's game-thread tick"), Env->Run(TEXT("relay.lines")), FString(TEXT("0")));

	// Then every line does, over the next frames
	const FString Expected = FString::FromInt(NumThreads * LinesPerThread);
	const double Deadline = FPlatformTime::Seconds() + 10.0;
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, Env, Expected, Deadline]()
	{
		const FString Seen = Env->Run(TEXT("relay.lines"));
		if (Seen != Expected && FPlatformTime::Seconds() < Deadline)
		{
			return false;
		}
		TestEqual(TEXT("Every line relayed on the game thread"), Seen, Expected);
		Env->Teardown();
		return true;
	}));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
