#include <ydb/services/scheme_secret/iam_delegation_reader.h>
#include <ydb/services/scheme_secret/service.h>
#include <ydb/services/scheme_secret/secret_credentials.h>
#include <ydb/core/base/iam_delegation.h>
#include <ydb/core/security/iam_delegation/iam_delegated_token_service.h>
#include <ydb/core/security/token_manager/token_manager.h>
#include <ydb/library/ycloud/api/iam_token_service.h>
#include <util/random/random.h>
#include <ydb/core/base/path.h>

#include <deque>
#include <functional>
#include <ydb/core/security/iam_delegation/tablet/ut/requests.h>
#include <ydb/core/tx/scheme_cache/scheme_cache.h>

namespace NKikimr::NSecret {
namespace {

using namespace NIamDelegation::NTests;
using TReference = NKqp::TEvDescribeSecretsResponse::TSecretReference;

struct TReadFixture {
    TTestContext Context;
    TReference Reference;
    bool SchemaExists = true;
    bool AccessAllowed = true;
    THashMap<TString, TReference> AdditionalSchemaReferences;
    ui32 MintCalls = 0;
    TInstant UsableUntil;
    TActorId HeldRecipient;
    ui64 HeldCookie = 0;
    NIamDelegation::TTokenKey HeldKey;
    bool HoldMint = false;
    Ydb::StatusIds::StatusCode MintFailureStatus = Ydb::StatusIds::UNAVAILABLE;
    ui32 MintFailuresLeft = 0;
    THashSet<TActorId> ScheduledActors;
    TTestActorRuntimeBase::TScheduledEventFilter PreviousScheduledFilter;
    TTestActorRuntimeBase::TRegistrationObserver PreviousRegistrationObserver;

    class TServices : public NActors::TActorBootstrapped<TServices> {
    public:
        explicit TServices(TReadFixture& fixture) : Fixture(fixture) {}
        void Bootstrap() { Become(&TServices::StateWork); }
        STRICT_STFUNC(StateWork,
            hFunc(NIamDelegation::TEvIamDelegation::TEvGetToken, HandleToken);
            hFunc(TEvTxProxySchemeCache::TEvNavigateKeySet, HandleSchema);
        )
        void HandleToken(NIamDelegation::TEvIamDelegation::TEvGetToken::TPtr& ev) {
            ++Fixture.MintCalls;
            UNIT_ASSERT_VALUES_EQUAL(ev->Get()->Key.ServiceId, "ydb");
            UNIT_ASSERT_VALUES_EQUAL(ev->Get()->Key.MicroserviceId, "data-plane");
            UNIT_ASSERT_VALUES_EQUAL(ev->Get()->Key.ResourceType, "resource-manager.cloud");
            if (Fixture.HoldMint) {
                Fixture.HeldRecipient = ev->Sender;
                Fixture.HeldCookie = ev->Cookie;
                Fixture.HeldKey = ev->Get()->Key;
            } else {
                Send(ev->Sender, Fixture.Token(ev->Get()->Key), 0, ev->Cookie);
            }
        }
        void HandleSchema(TEvTxProxySchemeCache::TEvNavigateKeySet::TPtr& ev) {
            auto request = std::move(ev->Get()->Request);
            UNIT_ASSERT(request->UserToken);
            UNIT_ASSERT_VALUES_EQUAL(request->UserToken->GetUserSID(), "reader");
            for (auto& entry : request->ResultSet) {
                FillSchemaEntry(entry);
            }
            Send(ev->Sender, new TEvTxProxySchemeCache::TEvNavigateKeySetResult(request.Release()), 0, ev->Cookie);
        }
    private:
        void FillSchemaEntry(NSchemeCache::TSchemeCacheNavigate::TEntry& entry) {
            UNIT_ASSERT(entry.SyncVersion);
            UNIT_ASSERT_VALUES_EQUAL(entry.Access, ui32(NACLib::SelectRow));
            if (!Fixture.AccessAllowed) {
                entry.Status = NSchemeCache::TSchemeCacheNavigate::EStatus::AccessDenied;
                return;
            }
            if (!Fixture.SchemaExists) {
                entry.Status = NSchemeCache::TSchemeCacheNavigate::EStatus::PathErrorUnknown;
                return;
            }
            const auto found = Fixture.AdditionalSchemaReferences.find(CanonizePath(entry.Path));
            const auto& reference = found == Fixture.AdditionalSchemaReferences.end()
                ? Fixture.Reference : found->second;
            entry.Status = NSchemeCache::TSchemeCacheNavigate::EStatus::Ok;
            entry.Kind = NSchemeCache::TSchemeCacheNavigate::KindSecret;
            auto self = MakeIntrusive<NSchemeCache::TSchemeCacheNavigate::TDirEntryInfo>();
            self->Info.SetSchemeshardId(reference.PathOwnerId);
            self->Info.SetPathId(reference.PathLocalId);
            entry.Self = self;
            auto secret = MakeIntrusive<NSchemeCache::TSchemeCacheNavigate::TSecretInfo>();
            auto* locator = secret->Description.MutableIamDelegation();
            locator->SetTabletId(reference.TabletId);
            locator->SetDatabaseIncarnation(reference.DatabaseIncarnation);
            locator->SetCreateOperationId(reference.CreateOperationId);
            entry.SecretInfo = secret;
        }

        TReadFixture& Fixture;
    };

    TReadFixture() {
        CreateActive(Context);
        Reference = {TTestContext::TabletId, "database-incarnation-1", "create-1", 100, 42};
        UsableUntil = Context.GetRuntime().GetCurrentTime() + TDuration::Hours(1);
        auto& runtime = Context.GetRuntime();
        // Tablet maintenance timers are irrelevant to these reads and would add
        // thousands of scheduler turns while advancing a multi-minute deadline.
        // Keep timers for the reader/resolver/producer and all of their children.
        PreviousRegistrationObserver = runtime.SetRegistrationObserverFunc(
            [this](auto& rt, const auto& parent, const auto& actor) {
                PreviousRegistrationObserver(rt, parent, actor);
                if (ScheduledActors.contains(parent)) {
                    ScheduledActors.insert(actor);
                }
            });
        PreviousScheduledFilter = runtime.SetScheduledEventFilter(
            [this](auto&, auto& event, auto, auto&) {
                return !ScheduledActors.contains(event->GetRecipientRewrite());
            });
        const auto service = runtime.Register(new TServices(*this));
        runtime.RegisterService(NIamDelegation::MakeIamDelegatedTokenServiceId(), service);
        runtime.RegisterService(MakeSchemeCacheID(), service);
    }

    ~TReadFixture() {
        auto& runtime = Context.GetRuntime();
        runtime.SetScheduledEventFilter(std::move(PreviousScheduledFilter));
        runtime.SetRegistrationObserverFunc(std::move(PreviousRegistrationObserver));
    }

    void EnableSchedule(const TActorId& actor) {
        ScheduledActors.insert(actor);
        Context.GetRuntime().EnableScheduleForActor(actor);
    }

    NIamDelegation::TEvIamDelegation::TEvGetTokenResult* Token(const NIamDelegation::TTokenKey& key) {
        auto* result = new NIamDelegation::TEvIamDelegation::TEvGetTokenResult;
        result->Key = key;
        if (MintFailuresLeft) {
            --MintFailuresLeft;
            result->Status = MintFailureStatus;
            result->Issues.AddIssue("specific IAM mint failure");
            return result;
        }
        result->Token = "token-for-" + key.ServiceAccountId;
        result->UsableUntil = UsableUntil;
        result->ExpiresAt = UsableUntil + TDuration::Minutes(5);
        return result;
    }

    template<class TCondition>
    void Until(TCondition condition, TDuration timeout = TDuration::Minutes(10)) {
        if (!condition()) {
            TDispatchOptions options;
            options.CustomFinalCondition = condition;
            options.FinalEvents.emplace_back([](IEventHandle&) { return false; });
            Context.GetRuntime().DispatchEvents(options, timeout);
        }
        UNIT_ASSERT(condition());
    }

    NThreading::TFuture<NKqp::TEvDescribeSecretsResponse::TDescription> StartThroughService(
            TDescribeSecretSettings settings = {}, TVector<TString> paths = {"/Root/database/secret"}) {
        auto& runtime = Context.GetRuntime();
        runtime.GetAppData(0).FeatureFlags.SetEnableIamDelegationSecrets(true);
        const auto service = runtime.Register(new TDescribeSchemaSecretsService());
        EnableSchedule(service);
        auto promise = NThreading::NewPromise<NKqp::TEvDescribeSecretsResponse::TDescription>();
        runtime.Send(new IEventHandle(service, runtime.AllocateEdgeActor(),
            new TDescribeSchemaSecretsService::TEvResolveSecret(
                MakeIntrusive<NACLib::TUserToken>("reader", TVector<TString>{"readers"}),
                "/Root/database", paths, promise, std::move(settings))), 0, true);
        return promise.GetFuture();
    }

    NKqp::TEvDescribeSecretsResponse::TDescription ReadThroughService(TDescribeSecretSettings settings = {}) {
        auto future = StartThroughService(std::move(settings));
        Until([&] { return future.HasValue(); });
        return future.GetValue();
    }

    TActorId StartRead() {
        auto& runtime = Context.GetRuntime();
        const auto edge = runtime.AllocateEdgeActor();
        const auto reader = runtime.Register(CreateIamDelegationSecretReaderActor(edge, 123, "/Root/database/secret",
            "/Root/database", MakeIntrusive<NACLib::TUserToken>("reader", TVector<TString>{"readers"}), Reference));
        EnableSchedule(reader);
        return edge;
    }

    THolder<TEvIamDelegationSecretReadResult> FinishRead(const TActorId& edge) {
        auto response = Context.GetRuntime().GrabEdgeEvent<TEvIamDelegationSecretReadResult>(edge);
        UNIT_ASSERT_VALUES_EQUAL(response->Cookie, 123);
        return response->Release();
    }

    void WaitForHeldMint() {
        TDispatchOptions options;
        options.CustomFinalCondition = [&] { return bool(HeldRecipient); };
        Context.GetRuntime().DispatchEvents(options);
        UNIT_ASSERT(HeldRecipient);
    }

    void ReleaseMint() {
        Context.GetRuntime().Send(new IEventHandle(HeldRecipient, TActorId(), Token(HeldKey), 0, HeldCookie));
        HeldRecipient = {};
        HoldMint = false;
    }
};

struct TRealTokenProducer {
    using TCloudToken = NCloud::TEvIamTokenService;
    TReadFixture& Fixture;
    TActorId Manager;
    TActorId Actor;
    ui32 SubscriptionsSeen = 0;
    ui32 MintCalls = 0;
    std::deque<TAutoPtr<IEventHandle>> Mints;
    std::function<void(IEventHandle&)> OnMint;
    TTestActorRuntime::TEventObserverHolder SubscriptionObserver;
    TTestActorRuntime::TEventObserverHolder MintObserver;

    explicit TRealTokenProducer(TReadFixture& fixture)
        : Fixture(fixture)
    {
        auto& runtime = Fixture.Context.GetRuntime();
        SubscriptionObserver = runtime.AddObserver<TEvTokenManager::TEvSubscribeUpdateToken>(
            [&](auto& event) { ++SubscriptionsSeen; event.Reset(); });
        MintObserver = runtime.AddObserver<TCloudToken::TEvCreateForServiceRequest>([&](auto& event) {
            ++MintCalls;
            if (OnMint) {
                OnMint(*event);
                event.Reset();
            } else {
                Mints.emplace_back(event.Release());
            }
        });
        NIamDelegation::TIamDelegationSettings settings;
        settings.Config.SetTokenServiceEndpoint("localhost:1");
        settings.Config.SetSystemTokenName("platform-account");
        settings.Config.SetEnableSsl(false);
        Manager = runtime.AllocateEdgeActor();
        runtime.RegisterService(MakeTokenManagerID(), Manager);
        Actor = runtime.Register(NIamDelegation::CreateIamDelegatedTokenService(settings));
        runtime.RegisterService(NIamDelegation::MakeIamDelegatedTokenServiceId(), Actor);
        Fixture.EnableSchedule(Actor);
        Fixture.Until([&] { return SubscriptionsSeen == 1; }, TDuration::Seconds(1));
        UpdateCredential("platform-token-1");
    }

    void UpdateCredential(const TString& token) {
        Fixture.Context.GetRuntime().Send(new IEventHandle(Actor, Manager,
            new TEvTokenManager::TEvUpdateToken("platform-account", token,
                {TEvTokenManager::TStatus::ECode::SUCCESS, {}})));
    }

    TAutoPtr<IEventHandle> TakeMint() {
        Fixture.Until([&] { return !Mints.empty(); });
        TAutoPtr<IEventHandle> event(Mints.front().Release());
        Mints.pop_front();
        return event;
    }

    void Reply(const IEventHandle& request, const TString& token, TDuration lifetime = TDuration::Minutes(10)) {
        auto& runtime = Fixture.Context.GetRuntime();
        auto response = MakeHolder<TCloudToken::TEvCreateForServiceResponse>();
        response->Response.set_iam_token(token);
        response->Response.mutable_expires_at()->set_seconds((runtime.GetCurrentTime() + lifetime).Seconds());
        runtime.Send(new IEventHandle(request.Sender, request.Recipient, response.Release(), 0, request.Cookie));
    }
};


} // namespace

Y_UNIT_TEST_SUITE(IamDelegationSecretReader) {
    Y_UNIT_TEST(ProviderSchemaTimeoutReleasesCoalescedCallsAndFencesLateReply) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        runtime.GetAppData(0).FeatureFlags.SetEnableIamDelegationSecrets(true);
        fixture.UsableUntil = Max(TInstant::Now(), runtime.GetCurrentTime()) + TDuration::Hours(1);
        auto timers = runtime.SetScheduledEventFilter([](auto&, auto&, auto, auto&) { return false; });
        Y_DEFER { runtime.SetScheduledEventFilter(std::move(timers)); };
        const auto resolver = runtime.Register(new TDescribeSchemaSecretsService());
        runtime.RegisterService(MakeDescribeSchemaSecretServiceId(runtime.GetNodeId()), resolver);
        auto provider = CreateRefreshingSecretCredentialsProviderFactory(runtime.GetActorSystem(0),
            "/Root/database/secret", "/Root/database", fixture.Reference,
            MakeIntrusive<NACLib::TUserToken>("reader", TVector<TString>{"readers"}),
            EBearerPrefix::None)->CreateProvider();
        THolder<IEventHandle> delayed;
        ui32 navigations = 0;
        auto navigation = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySetResult>([&](auto& event) {
            if (++navigations == 1) {
                delayed.Reset(event.Release());
            }
        });
        auto first = provider->GetAuthInfoAsync();
        auto concurrent = provider->GetAuthInfoAsync();
        fixture.Until([&] { return bool(delayed); });
        runtime.SimulateSleep(TDuration::Seconds(31));
        UNIT_ASSERT_C(first.HasException(), "A stalled schema phase must release the shared provider wait");
        UNIT_ASSERT(concurrent.HasException());

        fixture.HoldMint = true;
        auto newer = provider->GetAuthInfoAsync();
        fixture.Until([&] { return bool(fixture.HeldRecipient); });
        const auto mints = fixture.MintCalls;
        runtime.Send(delayed.Release(), 0, true);
        runtime.SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT(!newer.HasValue());
        UNIT_ASSERT(!newer.HasException());
        UNIT_ASSERT_VALUES_EQUAL_C(fixture.MintCalls, mints,
            "A timed-out request must not restart acquisition after its late schema reply");
        fixture.ReleaseMint();
        fixture.Until([&] { return newer.HasValue() || newer.HasException(); });
        UNIT_ASSERT_VALUES_EQUAL(newer.GetValue(), "token-for-service-account-1");
    }

    Y_UNIT_TEST(PathResolverTimesOutInitialNavigationAndDiscardsLateResponse) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        THolder<IEventHandle> delayed;
        auto navigation = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySetResult>([&](auto& event) {
            UNIT_ASSERT(!delayed);
            delayed.Reset(event.Release());
        });
        auto resolved = fixture.StartThroughService();
        fixture.Until([&] { return bool(delayed); });
        runtime.SimulateSleep(TDuration::Seconds(31));
        UNIT_ASSERT_C(resolved.HasValue(), "The initial path lookup needs a finite schema-phase deadline");
        UNIT_ASSERT_VALUES_EQUAL(resolved.GetValue().Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
        navigation.Remove();
        runtime.Send(delayed.Release(), 0, true);
        runtime.SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
    }

    Y_UNIT_TEST(MissingResolverReleasesCoalescedProviderCalls) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        auto timers = runtime.SetScheduledEventFilter([](auto&, auto&, auto, auto&) { return false; });
        Y_DEFER { runtime.SetScheduledEventFilter(std::move(timers)); };
        // TReadFixture registers schema and IAM boundaries, but no path resolver.
        auto provider = CreateRefreshingSecretCredentialsProviderFactory(runtime.GetActorSystem(0),
            "/Root/database/secret", "/Root/database", fixture.Reference,
            MakeIntrusive<NACLib::TUserToken>("reader", TVector<TString>{}),
            EBearerPrefix::None)->CreateProvider();
        auto first = provider->GetAuthInfoAsync();
        auto concurrent = provider->GetAuthInfoAsync();
        runtime.SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT_C(first.HasException(), "A missing resolver must not leave the provider pending");
        UNIT_ASSERT(concurrent.HasException());
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
    }

    Y_UNIT_TEST(ResolverShutdownReleasesCoalescedProviderCalls) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        auto timers = runtime.SetScheduledEventFilter([](auto&, auto&, auto, auto&) { return false; });
        Y_DEFER { runtime.SetScheduledEventFilter(std::move(timers)); };
        const auto resolver = runtime.Register(new TDescribeSchemaSecretsService());
        runtime.RegisterService(MakeDescribeSchemaSecretServiceId(runtime.GetNodeId()), resolver);
        auto provider = CreateRefreshingSecretCredentialsProviderFactory(runtime.GetActorSystem(0),
            "/Root/database/secret", "/Root/database", fixture.Reference,
            MakeIntrusive<NACLib::TUserToken>("reader", TVector<TString>{}),
            EBearerPrefix::None)->CreateProvider();
        THolder<IEventHandle> delayed;
        auto navigation = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySetResult>([&](auto& event) {
            UNIT_ASSERT(!delayed);
            delayed.Reset(event.Release());
        });
        auto first = provider->GetAuthInfoAsync();
        auto concurrent = provider->GetAuthInfoAsync();
        fixture.Until([&] { return bool(delayed); });
        runtime.Send(new IEventHandle(resolver, {}, new TEvents::TEvPoison));
        runtime.SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT_C(first.HasException(), "Resolver shutdown must complete its owned promises");
        UNIT_ASSERT(concurrent.HasException());
        navigation.Remove();
        runtime.Send(delayed.Release(), 0, true);
        runtime.SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
    }


    Y_UNIT_TEST(LongLivedReaderMintsWithRotatedPlatformCredential) {
        TReadFixture fixture;
        TRealTokenProducer producer(fixture);
        auto& runtime = fixture.Context.GetRuntime();
        const auto began = runtime.GetCurrentTime();
        TString expectedCredential = "platform-token-1";
        TString latestToken;
        TVector<TString> usedCredentials;
        producer.OnMint = [&](IEventHandle& event) {
            const auto& request = *event.Get<TRealTokenProducer::TCloudToken::TEvCreateForServiceRequest>();
            UNIT_ASSERT_VALUES_EQUAL(request.Token, expectedCredential);
            UNIT_ASSERT_VALUES_EQUAL(request.Request.target_service_account_id(), "service-account-1");
            UNIT_ASSERT_VALUES_EQUAL(request.Request.service_id(), "ydb");
            UNIT_ASSERT_VALUES_EQUAL(request.Request.microservice_id(), "data-plane");
            UNIT_ASSERT(!request.Token.Contains("creator-bearer-sentinel"));
            usedCredentials.push_back(request.Token);
            latestToken = TStringBuilder() << "delegated-token-" << producer.MintCalls;
            producer.Reply(event, latestToken, TDuration::Minutes(12));
        };
        // Only schema identity and saved delegation state are passed to the real
        // reader. The creator's bearer is absent from both the reader and producer.
        auto first = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL(first->Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(first->Token, latestToken);
        const auto firstToken = first->Token;
        for (ui32 use = 0; use < 16; ++use) {
            if (use == 1) {
                // Retire the old platform credential before any refresh is due.
                expectedCredential = "platform-token-2";
                producer.UpdateCredential(expectedCredential);
                runtime.SimulateSleep(TDuration::MilliSeconds(1));
            }
            runtime.SimulateSleep(TDuration::Minutes(4));
            const auto response = fixture.FinishRead(fixture.StartRead());
            UNIT_ASSERT_VALUES_EQUAL_C(response->Status, Ydb::StatusIds::SUCCESS, response->Issues.ToString());
            UNIT_ASSERT_VALUES_EQUAL(response->Token, latestToken);
            UNIT_ASSERT(runtime.GetCurrentTime() < response->UsableUntil);
            UNIT_ASSERT(!response->Issues.ToString().Contains("platform-token-"));
        }
        UNIT_ASSERT(runtime.GetCurrentTime() - began >= TDuration::Hours(1));
        UNIT_ASSERT_VALUES_UNEQUAL(latestToken, firstToken);
        UNIT_ASSERT_C(producer.MintCalls > 8, "A long-lived consumer did not exercise autonomous refresh");
        UNIT_ASSERT_VALUES_EQUAL(usedCredentials.front(), "platform-token-1");
        for (size_t i = 1; i < usedCredentials.size(); ++i) {
            UNIT_ASSERT_VALUES_EQUAL(usedCredentials[i], "platform-token-2");
        }
        UNIT_ASSERT_VALUES_EQUAL(producer.SubscriptionsSeen, 1);
    }

    Y_UNIT_TEST(CancelledReaderLeavesSharedMintAndIndependentAuthorizationIntact) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        auto other = fixture.Context.Call(StageCreateRequest("create-other", Binding("other-referrer"),
            "/Root/database/other", "database-incarnation-1", 11)).GetDelegation();
        other = fixture.Context.Call(BindRequest(other, SecretIdentity(43))).GetDelegation();
        other = CompleteSetup(fixture.Context, other).GetDelegation();
        const auto otherBefore = fixture.Context.Call(PromoteRequest(other,
            GetSecret(fixture.Context, SecretIdentity(43)).GetRevision())).GetDelegation();
        const TReference otherReference{TTestContext::TabletId, "database-incarnation-1", "create-other", 100, 43};
        TRealTokenProducer producer(fixture);
        THashMap<TActorId, TVector<THolder<TEvIamDelegationSecretReadResult>>> replies;
        ui32 getCalls = 0;
        ui32 deniedChecks = 0;
        auto gets = runtime.AddObserver<NIamDelegation::TEvIamDelegation::TEvGetToken>([&](auto& event) {
            ++getCalls;
            UNIT_ASSERT(event->Get()->Key == NIamDelegation::TTokenKey(
                "service-account-1", "cloud-1", "ydb", "data-plane", "resource-manager.cloud"));
        });
        auto responses = runtime.AddObserver<TEvIamDelegationSecretReadResult>([&](auto& event) {
            // Consume each result: an edge mailbox can be observed repeatedly
            // before GrabEdgeEvent removes the same queued event.
            replies[event->Recipient].emplace_back(event->Release());
            event.Reset();
        });
        auto checks = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySet>([&](auto& event) {
            if (event->Get()->Request->UserToken->GetUserSID() != "denied-reader") {
                return;
            }
            auto request = std::move(event->Get()->Request);
            UNIT_ASSERT_VALUES_EQUAL(request->ResultSet.size(), 1);
            auto& entry = request->ResultSet.front();
            UNIT_ASSERT(entry.SyncVersion);
            UNIT_ASSERT_VALUES_EQUAL(entry.Access, ui32(NACLib::SelectRow));
            UNIT_ASSERT_VALUES_EQUAL(CanonizePath(entry.Path), "/Root/database/other");
            entry.Status = NSchemeCache::TSchemeCacheNavigate::EStatus::AccessDenied;
            ++deniedChecks;
            runtime.Send(new IEventHandle(event->Sender, event->Recipient,
                new TEvTxProxySchemeCache::TEvNavigateKeySetResult(request.Release()), 0, event->Cookie));
            event.Reset();
        });
        const auto start = [&](const TString& path, const TReference& reference, const TString& sid) {
            const auto edge = runtime.AllocateEdgeActor();
            const auto actor = runtime.Register(CreateIamDelegationSecretReaderActor(edge, 123, path,
                "/Root/database", MakeIntrusive<NACLib::TUserToken>(sid, TVector<TString>{}), reference));
            fixture.EnableSchedule(actor);
            return std::pair(edge, actor);
        };
        const auto cancelled = start("/Root/database/secret", fixture.Reference, "reader");
        const auto allowed = start("/Root/database/secret", fixture.Reference, "reader");
        const auto denied = start("/Root/database/other", otherReference, "denied-reader");
        // The remaining reader receives the first path's schema identity, which must
        // not authorize the second immutable reference even though the mint is shared.
        const auto changed = start("/Root/database/other", otherReference, "reader");
        fixture.Until([&] { return getCalls == 4 && producer.MintCalls == 1; });
        auto mint = producer.TakeMint();
        UNIT_ASSERT_VALUES_EQUAL(mint->Get<TRealTokenProducer::TCloudToken::TEvCreateForServiceRequest>()->Token,
            "platform-token-1");
        runtime.Send(new IEventHandle(cancelled.second, {}, new TEvents::TEvPoison));
        runtime.SimulateSleep(TDuration::MilliSeconds(1));
        producer.Reply(*mint, "shared-token", TDuration::Minutes(20));
        fixture.Until([&] {
            return !replies[allowed.first].empty() && !replies[denied.first].empty()
                && !replies[changed.first].empty();
        });
        const auto& success = replies[allowed.first].front();
        UNIT_ASSERT_VALUES_EQUAL(success->Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(success->Token, "shared-token");
        const auto& refused = replies[denied.first].front();
        UNIT_ASSERT_VALUES_EQUAL(refused->Status, Ydb::StatusIds::UNAUTHORIZED);
        UNIT_ASSERT(refused->Token.empty());
        const auto& stale = replies[changed.first].front();
        UNIT_ASSERT_VALUES_EQUAL(stale->Status, Ydb::StatusIds::NOT_FOUND);
        UNIT_ASSERT(stale->Token.empty());
        UNIT_ASSERT_VALUES_EQUAL(deniedChecks, 1);
        UNIT_ASSERT_VALUES_EQUAL(producer.MintCalls, 1);
        UNIT_ASSERT_VALUES_EQUAL(getCalls, 4);
        // Exercise abandoned reader/producer wait timers before the healthy refresh.
        runtime.SimulateSleep(NIamDelegation::TIamDelegationSettings::MintAttemptTimeout() + TDuration::Seconds(2));
        UNIT_ASSERT_VALUES_EQUAL(replies[cancelled.first].size(), 0);
        UNIT_ASSERT_VALUES_EQUAL(replies[allowed.first].size(), 1);
        UNIT_ASSERT_VALUES_EQUAL(replies[denied.first].size(), 1);
        UNIT_ASSERT_VALUES_EQUAL(replies[changed.first].size(), 1);
        UNIT_ASSERT_VALUES_EQUAL(GetDelegation(fixture.Context, "create-other").SerializeAsString(),
            otherBefore.SerializeAsString());
    }

    Y_UNIT_TEST(DefaultResolverAndConcurrentReaderWaitThroughRealProducerBackoff) {
        TReadFixture fixture;
        SetRandomSeed(42);
        auto& runtime = fixture.Context.GetRuntime();
        using TCloudToken = NCloud::TEvIamTokenService;
        TActorId producer;
        TDuration longBackoff;
        ui32 subscriptionsSeen = 0;
        ui32 mintCalls = 0;
        ui32 getCalls = 0;
        ui32 readerReplies = 0;
        bool recover = false;
        TTestActorRuntimeBase::TScheduledEventFilter previousFilter;
        previousFilter = runtime.SetScheduledEventFilter([&](auto& rt, auto& event, TDuration delay, auto& deadline) {
            if (event->Recipient == producer && delay > TDuration::Seconds(65)
                    && delay <= TDuration::Seconds(75)) {
                longBackoff = delay;
            }
            return previousFilter(rt, event, delay, deadline);
        });
        Y_DEFER { runtime.SetScheduledEventFilter(std::move(previousFilter)); };
        auto subscriptions = runtime.AddObserver<TEvTokenManager::TEvSubscribeUpdateToken>(
            [&](auto& event) { ++subscriptionsSeen; event.Reset(); });
        auto mints = runtime.AddObserver<TCloudToken::TEvCreateForServiceRequest>([&](auto& event) {
            ++mintCalls;
            UNIT_ASSERT_C(mintCalls < 200, "Producer never reached its maximum backoff");
            UNIT_ASSERT_VALUES_EQUAL(event->Get()->Request.target_service_account_id(), "service-account-1");
            auto response = MakeHolder<TCloudToken::TEvCreateForServiceResponse>();
            response->Status.GRpcStatusCode = recover ? grpc::StatusCode::OK : grpc::StatusCode::UNAVAILABLE;
            response->Response.set_iam_token("recovered-token");
            response->Response.mutable_expires_at()->set_seconds(
                (runtime.GetCurrentTime() + TDuration::Hours(1)).Seconds());
            runtime.Send(new IEventHandle(event->Sender, event->Recipient, response.Release(), 0, event->Cookie));
            event.Reset();
        });
        auto gets = runtime.AddObserver<NIamDelegation::TEvIamDelegation::TEvGetToken>(
            [&](auto&) { ++getCalls; });
        auto replies = runtime.AddObserver<TEvIamDelegationSecretReadResult>([&](auto& event) {
            ++readerReplies;
            UNIT_ASSERT_VALUES_EQUAL_C(event->Get()->Status, Ydb::StatusIds::SUCCESS,
                event->Get()->Issues.ToString());
        });
        NIamDelegation::TIamDelegationSettings settings;
        settings.Config.SetTokenServiceEndpoint("localhost:1");
        settings.Config.SetSystemTokenName("system-account");
        settings.Config.SetEnableSsl(false);
        const auto manager = runtime.AllocateEdgeActor();
        runtime.RegisterService(MakeTokenManagerID(), manager);
        producer = runtime.Register(NIamDelegation::CreateIamDelegatedTokenService(settings));
        runtime.RegisterService(NIamDelegation::MakeIamDelegatedTokenServiceId(), producer);
        fixture.EnableSchedule(producer);
        fixture.Until([&] { return subscriptionsSeen == 1; }, TDuration::Seconds(1));
        runtime.Send(new IEventHandle(producer, manager, new TEvTokenManager::TEvUpdateToken(
            "system-account", "system-token", {TEvTokenManager::TStatus::ECode::SUCCESS, {}})));
        runtime.Send(new IEventHandle(producer, runtime.AllocateEdgeActor(),
            new NIamDelegation::TEvIamDelegation::TEvGetToken(
                {"service-account-1", "cloud-1", "ydb", "data-plane", "resource-manager.cloud"})));
        fixture.Until([&] { return longBackoff != TDuration::Zero(); });
        recover = true;
        const auto mintsBeforeRead = mintCalls;
        const auto getsBeforeRead = getCalls;
        const auto edge = fixture.StartRead();
        auto resolved = fixture.StartThroughService(); // exercise the default retry policy
        fixture.Until([&] { return getCalls == getsBeforeRead + 2; }, TDuration::Seconds(1));
        runtime.SimulateSleep(TDuration::Seconds(61));
        UNIT_ASSERT_VALUES_EQUAL(readerReplies, 0);
        UNIT_ASSERT_VALUES_EQUAL(getCalls, getsBeforeRead + 2); // neither reader abandoned the shared next attempt
        UNIT_ASSERT_VALUES_EQUAL(mintCalls, mintsBeforeRead);
        UNIT_ASSERT(!resolved.HasValue());
        fixture.Until([&] { return resolved.HasValue(); });
        const auto direct = fixture.FinishRead(edge);
        UNIT_ASSERT_VALUES_EQUAL(direct->Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(direct->Token, "recovered-token");
        UNIT_ASSERT_VALUES_EQUAL(resolved.GetValue().Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(resolved.GetValue().SecretValues.at(0), "recovered-token");
        UNIT_ASSERT_VALUES_EQUAL(mintCalls, mintsBeforeRead + 1);
        UNIT_ASSERT_VALUES_EQUAL(getCalls, getsBeforeRead + 2);
    }

    Y_UNIT_TEST(MissingTokenReplyTimesOutAndLateReplyIsIgnored) {
        TReadFixture fixture;
        fixture.HoldMint = true;
        const auto edge = fixture.StartRead();
        fixture.WaitForHeldMint();
        const auto started = fixture.Context.GetRuntime().GetCurrentTime();
        const auto result = fixture.FinishRead(edge);
        UNIT_ASSERT_VALUES_EQUAL(result->Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_STRING_CONTAINS(result->Issues.ToString(), "timed out");
        const auto elapsed = fixture.Context.GetRuntime().GetCurrentTime() - started;
        UNIT_ASSERT_C(elapsed > NIamDelegation::TIamDelegationSettings::MintAttemptTimeout(), elapsed);
        UNIT_ASSERT_C(elapsed < TDuration::Minutes(5), elapsed);
        ui32 lateReplies = 0;
        auto replies = fixture.Context.GetRuntime().AddObserver<TEvIamDelegationSecretReadResult>(
            [&](auto&) { ++lateReplies; });
        fixture.ReleaseMint();
        fixture.Context.GetRuntime().SimulateSleep(TDuration::Seconds(1));
        UNIT_ASSERT_VALUES_EQUAL(lateReplies, 0);
    }

    Y_UNIT_TEST(StorageWaitRemainsBounded) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        auto responses = runtime.AddObserver<NIamDelegation::TEvIamDelegationTablet::TEvResponse>(
            [&](auto& event) { event.Reset(); });
        const auto started = runtime.GetCurrentTime();
        const auto result = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL(result->Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_VALUES_EQUAL(runtime.GetCurrentTime() - started, TDuration::Seconds(30));
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
    }

    Y_UNIT_TEST(StaleTokenTimerDoesNotShortenBoundedSchemaWait) {
        TReadFixture fixture;
        fixture.HoldMint = true;
        auto& runtime = fixture.Context.GetRuntime();
        const auto edge = fixture.StartRead();
        fixture.WaitForHeldMint();
        runtime.SimulateSleep(NIamDelegation::TIamDelegationSettings::MintAttemptTimeout() - TDuration::Seconds(6));
        ui32 schemaRequests = 0;
        TVector<THolder<TEvIamDelegationSecretReadResult>> readerReplies;
        auto schemas = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySet>([&](auto& event) {
            ++schemaRequests;
            event.Reset();
        });
        auto replies = runtime.AddObserver<TEvIamDelegationSecretReadResult>([&](auto& event) {
            UNIT_ASSERT_VALUES_EQUAL(event->Recipient, edge);
            readerReplies.emplace_back(event->Release());
            event.Reset();
        });
        fixture.ReleaseMint();
        fixture.Until([&] { return schemaRequests == 1; });
        const auto schemaStarted = runtime.GetCurrentTime();
        runtime.SimulateSleep(TDuration::Seconds(8)); // the old token-phase deadline has passed
        UNIT_ASSERT_VALUES_EQUAL(readerReplies.size(), 0);
        fixture.Until([&] { return !readerReplies.empty(); });
        const auto& result = readerReplies.front();
        UNIT_ASSERT_VALUES_EQUAL(result->Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_VALUES_EQUAL(runtime.GetCurrentTime() - schemaStarted, TDuration::Seconds(30));
        UNIT_ASSERT_VALUES_EQUAL(readerReplies.size(), 1);
    }

    Y_UNIT_TEST(CancelledReaderIgnoresLateMintAndTimer) {
        TReadFixture fixture;
        fixture.HoldMint = true;
        auto& runtime = fixture.Context.GetRuntime();
        fixture.StartRead();
        fixture.WaitForHeldMint();
        ui32 readerReplies = 0;
        ui32 schemaRequests = 0;
        auto replies = runtime.AddObserver<TEvIamDelegationSecretReadResult>(
            [&](auto&) { ++readerReplies; });
        auto schemas = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySet>(
            [&](auto&) { ++schemaRequests; });
        runtime.Send(new IEventHandle(fixture.HeldRecipient, {}, new TEvents::TEvPoison));
        fixture.ReleaseMint();
        runtime.SimulateSleep(TDuration::Minutes(5));
        UNIT_ASSERT_VALUES_EQUAL(readerReplies, 0);
        UNIT_ASSERT_VALUES_EQUAL(schemaRequests, 0);
    }

    Y_UNIT_TEST(TokenAtUsableDeadlineDuringSchemaCheckIsNotReturned) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        fixture.UsableUntil = runtime.GetCurrentTime() + TDuration::Seconds(1);
        auto schemas = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySetResult>([&](auto&) {
            runtime.AdvanceCurrentTime(TDuration::Seconds(1));
        });
        const auto result = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL(result->Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_STRING_CONTAINS(result->Issues.ToString(), "expired during authorization");
    }

    Y_UNIT_TEST(BatchRejectsEarlierTokenExactlyAtItsUsableDeadline) {
        TReadFixture fixture;
        auto& runtime = fixture.Context.GetRuntime();
        const TString firstPath = "/Root/database/secret";
        const TString secondPath = "/Root/database/other";
        auto binding = Binding("other-referrer");
        binding.SetServiceAccountId("second-account");
        auto other = fixture.Context.Call(StageCreateRequest("create-other", binding,
            secondPath, "database-incarnation-1", 11)).GetDelegation();
        other = fixture.Context.Call(BindRequest(other, SecretIdentity(43))).GetDelegation();
        other = CompleteSetup(fixture.Context, other).GetDelegation();
        fixture.Context.Call(PromoteRequest(other, GetSecret(fixture.Context, SecretIdentity(43)).GetRevision()));
        fixture.AdditionalSchemaReferences[secondPath] = {
            TTestContext::TabletId, "database-incarnation-1", "create-other", 100, 43};

        fixture.UsableUntil = runtime.GetCurrentTime() + TDuration::Seconds(10);
        THolder<IEventHandle> secondMint;
        auto tokens = runtime.AddObserver<NIamDelegation::TEvIamDelegation::TEvGetTokenResult>([&](auto& event) {
            if (event->Get()->Key.ServiceAccountId == "second-account") {
                event->Get()->UsableUntil += TDuration::Hours(1);
                event->Get()->ExpiresAt += TDuration::Hours(1);
                secondMint.Reset(event.Release());
            }
        });
        bool firstAuthorized = false;
        auto schemas = runtime.AddObserver<TEvTxProxySchemeCache::TEvNavigateKeySetResult>([&](auto& event) {
            const auto& entries = event->Get()->Request->ResultSet;
            if (entries.size() == 1 && CanonizePath(entries.front().Path) == firstPath) {
                firstAuthorized = true;
            }
        });

        auto batch = fixture.StartThroughService({}, {firstPath, secondPath});
        fixture.Until([&] { return firstAuthorized && secondMint; });
        runtime.SimulateSleep(TDuration::MilliSeconds(1)); // let the authorized read finish
        UNIT_ASSERT(!batch.HasValue());
        UNIT_ASSERT(runtime.GetCurrentTime() < fixture.UsableUntil);
        tokens.Remove();
        runtime.AdvanceCurrentTime(fixture.UsableUntil - runtime.GetCurrentTime());
        runtime.Send(secondMint.Release(), 0, true);
        fixture.Until([&] { return batch.HasValue(); });
        const auto& result = batch.GetValue();
        UNIT_ASSERT_VALUES_EQUAL(runtime.GetCurrentTime(), fixture.UsableUntil);
        UNIT_ASSERT_VALUES_EQUAL(result.Status, Ydb::StatusIds::UNAVAILABLE);
        UNIT_ASSERT_STRING_CONTAINS(result.Issues.ToString(), "expired before the secret batch completed");
        UNIT_ASSERT(result.SecretValues.empty());
        UNIT_ASSERT(result.References.empty());
        UNIT_ASSERT(result.UsableUntil.empty());
    }

    Y_UNIT_TEST(SecretServiceRetriesEveryTransientMintStatusWithCallerPolicy) {
        for (const auto status : {Ydb::StatusIds::UNAVAILABLE, Ydb::StatusIds::TIMEOUT,
                Ydb::StatusIds::OVERLOADED, Ydb::StatusIds::INTERNAL_ERROR}) {
            TReadFixture fixture;
            fixture.MintFailureStatus = status;
            fixture.MintFailuresLeft = 1;
            const auto result = fixture.ReadThroughService({.RetryPolicy = MakeShortRetryPolicy()});
            UNIT_ASSERT_VALUES_EQUAL_C(result.Status, Ydb::StatusIds::SUCCESS,
                status << ": " << result.Issues.ToString());
            UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 2);
            UNIT_ASSERT_VALUES_EQUAL(result.SecretValues.at(0), "token-for-service-account-1");
        }
    }

    Y_UNIT_TEST(SecretServiceUsesDefaultRetryPolicyForTransientMintFailure) {
        TReadFixture fixture;
        fixture.MintFailuresLeft = 1;
        const auto result = fixture.ReadThroughService();
        UNIT_ASSERT_VALUES_EQUAL(result.Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 2);
    }

    Y_UNIT_TEST(SecretServiceDoesNotRetryDefinitiveMintErrors) {
        for (const auto status : {Ydb::StatusIds::UNAUTHORIZED, Ydb::StatusIds::NOT_FOUND,
                Ydb::StatusIds::BAD_REQUEST}) {
            TReadFixture fixture;
            fixture.MintFailureStatus = status;
            fixture.MintFailuresLeft = 1;
            const auto result = fixture.ReadThroughService({.RetryPolicy = MakeShortRetryPolicy()});
            UNIT_ASSERT_VALUES_EQUAL(result.Status, status);
            UNIT_ASSERT_STRING_CONTAINS(result.Issues.ToString(), "specific IAM mint failure");
            UNIT_ASSERT(result.SecretValues.empty());
            UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 1);
        }
    }

    Y_UNIT_TEST(SecretServiceHonorsCallerRetryBudgetAndFinalStatus) {
        TReadFixture fixture;
        fixture.MintFailureStatus = Ydb::StatusIds::TIMEOUT;
        fixture.MintFailuresLeft = 3;
        auto policy = IRetryPolicy<>::GetFixedIntervalPolicy(
            [] { return ERetryErrorClass::ShortRetry; }, TDuration::MilliSeconds(1),
            TDuration::MilliSeconds(1), 1);
        const auto result = fixture.ReadThroughService({.RetryPolicy = std::move(policy)});
        UNIT_ASSERT_VALUES_EQUAL(result.Status, Ydb::StatusIds::TIMEOUT);
        UNIT_ASSERT(result.SecretValues.empty());
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 2);
    }

    Y_UNIT_TEST(ReadsOnlyBoundActiveDelegationAndChecksAcl) {
        TReadFixture fixture;
        const auto result = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL_C(result->Status, Ydb::StatusIds::SUCCESS, result->Issues.ToString());
        UNIT_ASSERT_VALUES_EQUAL(result->Token, "token-for-service-account-1");
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 1);
        UNIT_ASSERT_VALUES_EQUAL(result->UsableUntil, fixture.UsableUntil);
    }

    Y_UNIT_TEST(CreatingOperationMismatchNeverMints) {
        TReadFixture fixture;
        fixture.Reference.CreateOperationId = "another-create";
        const auto result = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL(result->Status, Ydb::StatusIds::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(fixture.MintCalls, 0);
    }

    Y_UNIT_TEST(HeldTokenCannotCrossPromotion) {
        TReadFixture fixture;
        fixture.HoldMint = true;
        const auto edge = fixture.StartRead();
        fixture.WaitForHeldMint();
        auto binding = Binding("referrer-new");
        binding.SetServiceAccountId("new-account");
        const auto staged = fixture.Context.Call(StageAlterRequest(GetSecret(fixture.Context), "new", binding));
        const auto setup = CompleteSetup(fixture.Context, staged.GetDelegation());
        fixture.Context.Call(PromoteRequest(setup.GetDelegation(), GetSecret(fixture.Context).GetRevision()));
        fixture.ReleaseMint();
        UNIT_ASSERT_VALUES_EQUAL(fixture.FinishRead(edge)->Status, Ydb::StatusIds::UNAVAILABLE);
        const auto next = fixture.FinishRead(fixture.StartRead());
        UNIT_ASSERT_VALUES_EQUAL(next->Status, Ydb::StatusIds::SUCCESS);
        UNIT_ASSERT_VALUES_EQUAL(next->Token, "token-for-new-account");
    }

    Y_UNIT_TEST(SchemaDropEndsAccessBeforeLifecycleWorkerRetiresBinding) {
        TReadFixture fixture;
        fixture.HoldMint = true;
        const auto edge = fixture.StartRead();
        fixture.WaitForHeldMint();
        fixture.SchemaExists = false;
        fixture.ReleaseMint();
        UNIT_ASSERT_VALUES_EQUAL(fixture.FinishRead(edge)->Status, Ydb::StatusIds::NOT_FOUND);
        UNIT_ASSERT_VALUES_EQUAL(GetSecret(fixture.Context).GetState(), NProto::SECRET_LIVE);
    }

    Y_UNIT_TEST(ReusedSchemaPathCannotReuseOldAuthorization) {
        TReadFixture fixture;
        fixture.AdditionalSchemaReferences["/Root/database/secret"] = fixture.Reference;
        fixture.AdditionalSchemaReferences["/Root/database/secret"].PathLocalId = 43;
        UNIT_ASSERT_VALUES_EQUAL(fixture.FinishRead(fixture.StartRead())->Status, Ydb::StatusIds::NOT_FOUND);
    }

    Y_UNIT_TEST(AclRevocationDeniesAlreadyMintedValue) {
        TReadFixture fixture;
        fixture.AccessAllowed = false;
        UNIT_ASSERT_VALUES_EQUAL(fixture.FinishRead(fixture.StartRead())->Status, Ydb::StatusIds::UNAUTHORIZED);
    }

    Y_UNIT_TEST(TokenAtUsableDeadlineIsNotReturned) {
        TReadFixture fixture;
        fixture.UsableUntil = fixture.Context.GetRuntime().GetCurrentTime();
        UNIT_ASSERT_VALUES_EQUAL(fixture.FinishRead(fixture.StartRead())->Status, Ydb::StatusIds::UNAVAILABLE);
    }
}

} // namespace NKikimr::NSecret
