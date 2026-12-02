#include <ydb/library/actors/testlib/test_runtime.h>
#include <ydb/library/grpc/actor_client/grpc_service_client.h>
#include <ydb/library/ycloud/api/operation_service.h>
#include <grpcpp/server_builder.h>
#include <library/cpp/testing/unittest/registar.h>
#include <library/cpp/testing/unittest/tests_data.h>
#include <chrono>

Y_UNIT_TEST_SUITE(TPlaintextGrpcDeadline) {
    using namespace NKikimr;
    using namespace NActors;

    // Keep the native gRPC deadline live while the caller's clock expires.
    struct TQueuedOperationService {
        using TService = yandex::cloud::priv::iam::v1::OperationService;
        struct Stub {
            std::unique_ptr<TService::Stub> Inner;

            auto AsyncGet(grpc::ClientContext* context,
                    const yandex::cloud::priv::iam::v1::GetOperationRequest& request,
                    grpc::CompletionQueue* queue) {
                context->set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(30));
                context->set_wait_for_ready(true);
                return Inner->AsyncGet(context, request, queue);
            }
        };

        static auto NewStub(const std::shared_ptr<grpc::ChannelInterface>& channel) {
            return std::make_unique<Stub>(TService::NewStub(channel));
        }
    };

    class TQueuedGetActor : public NActors::TActor<TQueuedGetActor> {
        using TEvents = NCloud::TEvOperationService;
        using TClient = NGrpcActorClient::TGrpcServiceClient<TQueuedOperationService>;
        struct TGet : TClient::TGrpcRequest {
            static constexpr auto Request = &TQueuedOperationService::Stub::AsyncGet;
            using TRequestEventType = TEvents::TEvGetOperationRequest;
            using TResponseEventType = TEvents::TEvGetOperationResponse;
        };

        TClient Client;

        void Handle(TEvents::TEvGetOperationRequest::TPtr& ev) {
            const auto sender = ev->Sender;
            const auto deadline = TMonotonic::Now() + TDuration::Seconds(1);
            Client.MakeCall<TGet>(std::move(ev), deadline);
            Send(sender, new NActors::TEvents::TEvWakeup(deadline.GetValue()));
        }

        STFUNC(Receive) {
            switch (ev->GetTypeRewrite()) {
                hFunc(TEvents::TEvGetOperationRequest, Handle);
            }
        }

    public:
        explicit TQueuedGetActor(const NGrpcActorClient::TGrpcClientSettings& settings)
            : TActor(&TQueuedGetActor::Receive)
            , Client(settings)
        {}
    };

    Y_UNIT_TEST(CallerDeadlineIsCheckedBeforeSendingInitialMetadata) {
        class TUnavailableService : public yandex::cloud::priv::iam::v1::OperationService::Service {
        public:
            std::atomic_uint GetCalls = 0;
            grpc::Status Get(grpc::ServerContext*, const yandex::cloud::priv::iam::v1::GetOperationRequest*,
                    ydb::yc::priv::operation::Operation*) override {
                ++GetCalls;
                return {grpc::StatusCode::UNAVAILABLE, "server unavailable"};
            }
        } mock;
        NActors::TTestActorRuntimeBase runtime(1, false);
        runtime.AppendToLogSettings(NKikimrServices::EServiceKikimr_MIN, NKikimrServices::EServiceKikimr_MAX, [](auto component) {
            return NKikimrServices::EServiceKikimr_Name(static_cast<NKikimrServices::EServiceKikimr>(component));
        });
        runtime.Initialize();
        const auto sender = runtime.AllocateEdgeActor();
        TPortManager ports;
        const TString endpoint = "127.0.0.1:" + ToString(ports.GetPort());
        auto credentials = grpc::InsecureServerCredentials();
        NGrpcActorClient::TGrpcClientSettings settings;
        settings.Endpoint = endpoint;
        const auto queued = runtime.Register(new TQueuedGetActor(settings));
        using TEvents = NCloud::TEvOperationService;
        runtime.Send(new IEventHandle(queued, sender, new TEvents::TEvGetOperationRequest()));
        auto admission = runtime.GrabEdgeEvent<NActors::TEvents::TEvWakeup>(sender);
        const auto callerDeadline = TMonotonic::FromValue(admission->Get()->Tag);
        Sleep(callerDeadline - TMonotonic::Now());

        grpc::ServerBuilder builder;
        builder.AddListeningPort(endpoint, credentials);
        builder.RegisterService(&mock);
        auto server = builder.BuildAndStart();
        UNIT_ASSERT(server);
        auto expired = runtime.GrabEdgeEvent<TEvents::TEvGetOperationResponse>(sender);
        UNIT_ASSERT_VALUES_EQUAL(mock.GetCalls.load(), 0u);
        UNIT_ASSERT_VALUES_EQUAL(expired->Get()->Status.GRpcStatusCode, grpc::StatusCode::DEADLINE_EXCEEDED);
        UNIT_ASSERT_STRING_CONTAINS(expired->Get()->Status.Msg, "before sending gRPC metadata");

        auto request = MakeHolder<TEvents::TEvGetOperationRequest>();
        request->Deadline = TMonotonic::Now() + TDuration::Minutes(1);
        runtime.Send(new IEventHandle(queued, sender, request.Release()));
        runtime.GrabEdgeEvent<NActors::TEvents::TEvWakeup>(sender);
        auto live = runtime.GrabEdgeEvent<TEvents::TEvGetOperationResponse>(sender);
        UNIT_ASSERT_VALUES_EQUAL(live->Get()->Status.GRpcStatusCode, grpc::StatusCode::UNAVAILABLE);
        UNIT_ASSERT_STRING_CONTAINS(live->Get()->Status.Msg, "server unavailable");
        UNIT_ASSERT_VALUES_EQUAL(mock.GetCalls.load(), 1u);
    }

}
