UNITTEST()

SIZE(SMALL)

SRCS(queue_ut.cpp)

PEERDIR(
    ydb/library/actors/testlib
    ydb/library/grpc/actor_client
    ydb/library/ycloud/api
)

END()
