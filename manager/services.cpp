#include "manager/services.hpp"
#include "common/sample.hpp"
#include "common/query.hpp"

namespace lite {
namespace {
grpc::Status database_status(DbError error) {
    using Code = grpc::StatusCode;
    switch (error) {
    case DbError::cancelled: return {Code::CANCELLED, "cancelled before insert"};
    case DbError::not_found: return {Code::NOT_FOUND, "no record for this host"};
    case DbError::conflict: return {Code::ALREADY_EXISTS, "sample key reused with different content"};
    case DbError::unavailable: return {Code::UNAVAILABLE, "database unavailable"};
    case DbError::rejected: return {Code::INTERNAL, "database operation failed"};
    case DbError::unknown_commit: return {Code::UNKNOWN, "write outcome unknown", commit_unknown};
    case DbError::corrupt: return {Code::DATA_LOSS, "invalid stored sample"};
    }
    return {Code::INTERNAL, "database error"};
}
} // namespace

grpc::Status PushService::Push(grpc::ServerContext* context, const v1::MonitorInfo* request,
                               v1::PushReply* reply) try {
    if (!valid_sample(*request)) return {grpc::StatusCode::INVALID_ARGUMENT, "invalid sample"};
    if (context->IsCancelled()) return {grpc::StatusCode::CANCELLED, "cancelled before insert"};
    const auto id = store_.insert(*request, context->deadline(), [context] { return context->IsCancelled(); });
    reply->set_sample_id(request->sample_id());
    reply->set_record_id(id);
    return grpc::Status::OK;
} catch (DbError error) {
    return database_status(error);
} catch (...) {
    return {grpc::StatusCode::UNKNOWN, "write outcome unknown"};
}

grpc::Status QueryService::GetLatest(grpc::ServerContext* context, const v1::LatestRequest* request,
                                     v1::Record* reply) try {
    if (!valid_host(request->host_id())) return {grpc::StatusCode::INVALID_ARGUMENT, "invalid host"};
    *reply = store_.latest(request->host_id(), context->deadline());
    return grpc::Status::OK;
} catch (DbError error) {
    return database_status(error);
} catch (...) {
    return {grpc::StatusCode::INTERNAL, "read failed"};
}
grpc::Status QueryService::GetHistory(grpc::ServerContext* context, const v1::HistoryRequest* r,
                                      v1::HistoryReply* reply) try {
    if (!valid_host(r->host_id()) || !valid_history(*r))
        return {grpc::StatusCode::INVALID_ARGUMENT, "invalid history request"};
    *reply = store_.history(*r, context->deadline());
    return grpc::Status::OK;
} catch (DbError error) {
    return database_status(error);
} catch (...) {
    return {grpc::StatusCode::INTERNAL, "history read failed"};
}

grpc::Status QueryService::GetHealth(grpc::ServerContext* context, const v1::HealthRequest* r,
                                     v1::HealthReply* reply) try {
    if (!valid_host(r->host_id())) return {grpc::StatusCode::INVALID_ARGUMENT, "invalid host"};
    *reply = store_.health(r->host_id(), context->deadline());
    return grpc::Status::OK;
} catch (DbError error) {
    return database_status(error);
} catch (...) {
    return {grpc::StatusCode::INTERNAL, "health read failed"};
}

grpc::Status QueryService::GetRanking(grpc::ServerContext* context, const v1::RankingRequest* r,
                                      v1::RankingReply* reply) try {
    if (r->limit() > ranking_max) return {grpc::StatusCode::INVALID_ARGUMENT, "invalid ranking limit"};
    *reply = store_.ranking(r->limit() ? r->limit() : ranking_default, context->deadline());
    return grpc::Status::OK;
} catch (DbError error) {
    return database_status(error);
} catch (...) {
    return {grpc::StatusCode::INTERNAL, "ranking read failed"};
}
} // namespace lite
