#pragma once

#include <ydb/core/security/iam_delegation/tablet/iam_delegation.h>
#include <ydb/core/security/iam_delegation/tablet/public/events.h>

#include <ydb/core/testlib/basics/runtime.h>
#include <ydb/core/testlib/tablet_helpers.h>

#include <library/cpp/testing/unittest/registar.h>

namespace NKikimr::NIamDelegation::NTests {

enum class ECrashPoint {
    BeforeCommit,
    AfterDurableCommitBeforeComplete,
    ResponseLost,
};

// Rejects publication and its verification read at tablet ingress, before
// either can reach a transaction. Other operations continue to use the tablet.
class TSetupResultOutage {
public:
    TSetupResultOutage(TTestActorRuntimeBase& runtime, TActorId tablet)
        : Observer(runtime.AddObserver<TEvIamDelegationTablet::TEvRequest>([this, &runtime, tablet](auto& event) {
            if (event->GetRecipientRewrite() != tablet) {
                return;
            }
            const auto& request = event->Get()->Record;
            if (request.HasSetSetupResult()) {
                RejectedWrite = true;
            } else if (request.HasGetDelegation()) {
                RejectedRead = true;
            } else {
                return;
            }
            auto reply = MakeHolder<TEvIamDelegationTablet::TEvResponse>();
            reply->Record.SetStatus(NKikimrIamDelegation::STATUS_UNSPECIFIED);
            runtime.Send(new IEventHandle(event->Sender, tablet, reply.Release(), 0, event->Cookie));
            event.Reset();
        }))
    {}

    bool RejectedWriteAndRead() const { return RejectedWrite && RejectedRead; }

private:
    bool RejectedWrite = false;
    bool RejectedRead = false;
    TTestActorRuntimeBase::TEventObserverHolder Observer;
};

class TTestContext {
public:
    static constexpr ui64 TabletId = MakeTabletID(false, 1);

    explicit TTestContext(NFake::TStorage storage = {}, ui64 tabletId = TabletId)
        : InstanceTabletId(tabletId)
    {
        ReadyObserver = Runtime.AddObserver<TEvTablet::TEvReady>([this](auto& event) {
            const auto* ready = event->Get();
            if (ready->TabletID == InstanceTabletId) {
                CurrentGeneration = ready->Generation;
                CurrentTabletActor = ready->UserTabletActor;
            }
        });
        SetupTabletServices(Runtime, nullptr, false, std::move(storage));
        Runtime.GetAppData().FeatureFlags.SetEnableIamDelegationSecrets(true);
        const auto bootstrapper = CreateTestBootstrapper(
            Runtime,
            CreateTestTabletInfo(InstanceTabletId, TTabletTypes::IamDelegation),
            &CreateIamDelegationTablet);
        Runtime.EnableScheduleForActor(bootstrapper);
        WaitTabletReady(0, TActorId());
    }

    void Reboot() {
        const auto generation = CurrentGeneration;
        const auto actor = CurrentTabletActor;
        Runtime.Send(new IEventHandle(actor, TActorId(), new TEvents::TEvPoison));
        WaitTabletReady(generation, actor);
        InvalidateTabletResolverCache(Runtime, InstanceTabletId);
    }

    // Execute one request while a quiescent tablet is interrupted at a proven
    // boundary. There is deliberately no automatic request retry: the caller
    // must inspect durable state before deciding how to recover a lost reply.
    void CrashCall(NKikimrIamDelegation::TRequest request, ECrashPoint point) {
        const auto generation = CurrentGeneration;
        const auto actor = CurrentTabletActor;
        const auto systemActor = ResolveTablet(Runtime, InstanceTabletId, 0, true);
        const auto edge = Runtime.AllocateEdgeActor();
        const auto cookie = ++LastCookie;
        bool requestDelivered = false;
        ui32 injectionCount = 0;
        TActorId hiddenCommitRecipient;

        auto inject = [&](const TActorId& target) {
            UNIT_ASSERT_VALUES_EQUAL(injectionCount, 0);
            ++injectionCount;
            Runtime.Send(new IEventHandle(target, TActorId(), new TEvents::TEvPoison));
        };
        auto requests = Runtime.AddObserver<TEvIamDelegationTablet::TEvRequest>([&](auto& event) {
            if (event->Cookie == cookie && event->GetRecipientRewrite() == actor) {
                UNIT_ASSERT(!requestDelivered);
                requestDelivered = true;
            }
        });
        auto commits = Runtime.AddObserver<TEvTablet::TEvCommit>([&](auto& event) {
            if (point != ECrashPoint::BeforeCommit || !requestDelivered
                || event->Get()->TabletID != InstanceTabletId || event->Get()->Generation != generation) {
                return;
            }
            // The system tablet never receives this log commit. Destroy both
            // the system tablet and its executor, so an uncommitted write cannot
            // accidentally complete while the user tablet is being restarted.
            event.Reset();
            if (!injectionCount) {
                inject(systemActor);
            }
        });
        auto committed = Runtime.AddObserver<TEvTablet::TEvCommitResult>([&](auto& event) {
            if (point != ECrashPoint::AfterDurableCommitBeforeComplete || !requestDelivered
                || event->Get()->TabletID != InstanceTabletId || event->Get()->Generation != generation) {
                return;
            }
            UNIT_ASSERT_VALUES_EQUAL(event->Get()->Status, NKikimrProto::OK);
            if (!injectionCount) {
                hiddenCommitRecipient = event->GetRecipientRewrite();
                event.Reset();
                inject(actor);
            } else if (event->GetRecipientRewrite() == hiddenCommitRecipient) {
                // Preserve executor commit ordering: later results must not
                // cause Complete() to run for the hidden successful commit.
                event.Reset();
            }
        });
        auto responses = Runtime.AddObserver<TEvIamDelegationTablet::TEvResponse>([&](auto& event) {
            if (event->Cookie != cookie || event->GetRecipientRewrite() != edge) {
                return;
            }
            UNIT_ASSERT_C(point == ECrashPoint::ResponseLost,
                "Request replied before the selected crash boundary was reached");
            UNIT_ASSERT_VALUES_EQUAL_C(event->Get()->Record.GetStatus(), NKikimrIamDelegation::SUCCESS,
                event->Get()->Record.GetError());
            event.Reset();
            inject(actor);
        });
        auto event = MakeHolder<TEvIamDelegationTablet::TEvRequest>();
        event->Record.Swap(&request);
        Runtime.SendToPipe(InstanceTabletId, edge, event.Release(), 0,
            GetPipeConfigWithRetries(), TActorId(), cookie);
        WaitTabletReady(generation, actor);
        UNIT_ASSERT(requestDelivered);
        UNIT_ASSERT_VALUES_EQUAL(injectionCount, 1);
        InvalidateTabletResolverCache(Runtime, InstanceTabletId);
    }

    ui64 GetTabletId() const {
        return InstanceTabletId;
    }

    ui32 Generation() const {
        return CurrentGeneration;
    }

    TActorId TabletActor() const {
        return CurrentTabletActor;
    }

    TTestBasicRuntime& GetRuntime() {
        return Runtime;
    }

    void AdvanceTime(TDuration duration) {
        Runtime.AdvanceCurrentTime(duration);
    }

    NKikimrIamDelegation::TResponse Call(
        NKikimrIamDelegation::TRequest request,
        NKikimrIamDelegation::EStatus expectedStatus = NKikimrIamDelegation::SUCCESS)
    {
        auto event = MakeHolder<TEvIamDelegationTablet::TEvRequest>();
        event->Record.Swap(&request);
        auto response = Send(std::move(event));
        UNIT_ASSERT_VALUES_EQUAL_C(response.GetStatus(), expectedStatus, response.GetError());
        return response;
    }

    NKikimrIamDelegation::TResponse Send(THolder<TEvIamDelegationTablet::TEvRequest> request) {
        const auto edge = Runtime.AllocateEdgeActor();
        const auto cookie = ++LastCookie;
        Runtime.SendToPipe(InstanceTabletId, edge, request.Release(), 0,
            GetPipeConfigWithRetries(), TActorId(), cookie);
        auto response = Runtime.GrabEdgeEvent<TEvIamDelegationTablet::TEvResponse>(edge);
        UNIT_ASSERT_VALUES_EQUAL(response->Cookie, cookie);
        return response->Get()->Record;
    }

private:
    void WaitTabletReady(ui32 previousGeneration, const TActorId& previousActor) {
        TDispatchOptions options;
        options.CustomFinalCondition = [&] { return CurrentGeneration > previousGeneration; };
        Runtime.DispatchEvents(options, TDuration::Seconds(30));
        UNIT_ASSERT_C(CurrentGeneration > previousGeneration, "The target tablet did not enter a new ready generation");
        UNIT_ASSERT(CurrentTabletActor);
        UNIT_ASSERT_C(CurrentTabletActor != previousActor, "Reboot reused the old tablet actor");
    }

    const ui64 InstanceTabletId;
    TTestBasicRuntime Runtime;
    TTestActorRuntime::TEventObserverHolder ReadyObserver;
    ui32 CurrentGeneration = 0;
    TActorId CurrentTabletActor;
    ui64 LastCookie = 0;
};

} // namespace NKikimr::NIamDelegation::NTests
