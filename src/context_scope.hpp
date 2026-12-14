#pragma once
#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStringList>
#include <QUrl>
#include <QVector>

namespace loom_ai {
struct ContextSummaryTurn { QString runId, prompt, answer; };
struct ContextSummaryScope {
    QString conversationId;
    QStringList runIds;
    QByteArray digest;
    QUrl endpoint;
    QString model;
};

// The versioned, ordered encoding is shared by the sender and the SQLite writer.
inline QByteArray contextSummaryDigest(const QString& conversationId, const QVector<ContextSummaryTurn>& turns)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    auto append = [&](const QJsonArray& fields) {
        hash.addData(QJsonDocument(fields).toJson(QJsonDocument::Compact));
        hash.addData("\n", 1);
    };
    append({"loom.context-summary.v1", conversationId});
    for (const auto& turn : turns) append({turn.runId, turn.prompt, turn.answer});
    return hash.result().toHex();
}
} // namespace loom_ai
