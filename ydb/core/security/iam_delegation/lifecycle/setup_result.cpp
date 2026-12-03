#include "operations.h"

#include <ydb/core/security/iam_delegation/policy/retry.h>
#include <ydb/core/security/iam_delegation/tablet/public/setup_failure.h>
#include <ydb/core/util/backoff.h>
#include <ydb/library/actors/async/sleep.h>
#include <ydb/library/actors/core/actor_bootstrapped.h>
#include <ydb/library/actors/core/hfunc.h>

namespace NKikimr::NIamDelegation {
namespace {
using namespace NActors;
namespace P = NKikimrIamDelegation;

class TSetupResultPublisher final : public TActorBootstrapped<TSetupResultPublisher> {
public:
    TSetupResultPublisher(ui64 tabletId, P::TRequest request, ui64 replyCookie)
        : TabletId(tabletId)
        , InitialRequest(std::move(request))
        , ReplyCookie(replyCookie)
    {}

    void Bootstrap(TActorId caller) {
        Become(&TThis::StateWork);
        auto result = co_await Publish(std::move(InitialRequest));
        if (ReplyCookie) {
            auto reply = MakeHolder<TEvIamDelegationTablet::TEvResponse>();
            reply->Record.Swap(&result);
            Send(caller, reply.Release(), 0, ReplyCookie);
        }
        PassAway();
    }

private:
    async<P::TResponse> Publish(P::TRequest write) {
        auto* setup = write.MutableSetSetupResult();
        P::TRequest read;
        read.MutableGetDelegation()->SetOperationId(setup->GetOperationId());
        TBackoff retry(TRetrySettings::InitialDelay, TRetrySettings::MaxDelay);
        for (;;) {
            auto saved = co_await CallIamDelegationTablet(TabletId, write);
            if (saved.GetStatus() != P::STATUS_UNSPECIFIED && saved.GetStatus() != P::PRECONDITION_FAILED
                && saved.GetStatus() != P::CONFLICT) {
                co_return saved;
            }

            // A disconnected write may have committed. Keep the receipt across
            // failed reads until the tablet can attest to the current revision.
            auto current = co_await CallIamDelegationTablet(TabletId, read);
            while (current.GetStatus() == P::STATUS_UNSPECIFIED) {
                co_await AsyncSleepFor(retry.Next());
                current = co_await CallIamDelegationTablet(TabletId, read);
            }
            if (current.GetStatus() != P::SUCCESS) {
                co_return current;
            }
            const auto& record = current.GetDelegation();
            if (record.GetSetupOperationId() && setup->GetSetupOperationId()
                && record.GetSetupOperationId() != setup->GetSetupOperationId()) {
                current.SetStatus(P::CONFLICT);
                current.SetError("A different IAM setup operation ID is already recorded");
                co_return current;
            }
            if (record.GetSetupState() == P::SETUP_SUCCEEDED || record.GetSetupState() == P::SETUP_FAILED
                || (record.GetSetupState() == setup->GetOutcome()
                    && (setup->GetSetupOperationId().empty() || record.GetSetupOperationId() == setup->GetSetupOperationId()))) {
                co_return current;
            }
            if (!record.HasSecret() || (record.GetSetupState() != P::SETUP_STARTED && record.GetSetupState() != P::SETUP_UNKNOWN)) {
                co_return saved;
            }
            setup->SetExpectedRevision(record.GetRevision());
            co_await AsyncSleepFor(retry.Next());
        }
    }

    STRICT_STFUNC(StateWork,
        IgnoreFunc(TEvIamDelegationTablet::TEvResponse);
        cFunc(TEvents::TEvPoison::EventType, PassAway);
    )

    const ui64 TabletId;
    P::TRequest InitialRequest;
    const ui64 ReplyCookie;
};
} // namespace

void PublishIamSetupResult(ui64 tabletId, const P::TDelegation& delegation,
    const TDelegationOperationResult& result, ui64 replyCookie)
{
    P::TRequest request;
    auto* setup = request.MutableSetSetupResult();
    setup->SetOperationId(delegation.GetOperationId());
    setup->SetExpectedRevision(delegation.GetRevision());
    setup->SetSetupOperationId(result.OperationId);
    switch (result.Outcome) {
        case EDelegationOperationOutcome::Unknown:
        case EDelegationOperationOutcome::Accepted:
            setup->SetOutcome(P::SETUP_UNKNOWN);
            break;
        case EDelegationOperationOutcome::Succeeded:
            setup->SetOutcome(P::SETUP_SUCCEEDED);
            break;
        case EDelegationOperationOutcome::Failed:
            setup->SetOutcome(P::SETUP_FAILED);
            *setup->MutableSetupFailure() = MakeSetupFailure(result);
            break;
    }
    TActivationContext::AsActorContext().Register(new TSetupResultPublisher(tabletId, std::move(request), replyCookie));
}

} // namespace NKikimr::NIamDelegation
