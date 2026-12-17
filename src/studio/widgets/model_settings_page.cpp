#include "widgets/model_settings_page.hpp"
#include "engine/fit_planner.hpp"
#include "engine/hf_hub.hpp"
#include "engine/hw_probe.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QScrollArea>
#include <QStandardPaths>
#include <QTextStream>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace ciel::studio {

namespace {

QString findLlamaHostBinaryForMeasure() {
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        appDir + QStringLiteral("/ciel-llama-host"),
        appDir + QStringLiteral("/../llama_host/ciel-llama-host"),
        QStandardPaths::findExecutable(QStringLiteral("ciel-llama-host")),
    };
    for (const QString& c : candidates) {
        if (!c.isEmpty() && QFileInfo::exists(c) && QFileInfo(c).isExecutable()) {
            return QFileInfo(c).canonicalFilePath();
        }
    }
    return {};
}

bool parseBoolFlag(const QString& v) {
    const QString s = v.trimmed().toLower();
    return s == QLatin1String("true") || s == QLatin1String("1") || s == QLatin1String("on") || s == QLatin1String("yes");
}

struct IniDocument {
    QStringList headerLines;
    QList<QPair<QString, QList<QPair<QString, QString>>>> sections; // section -> ordered key/value
};

IniDocument parseIniDocument(const QString& path) {
    IniDocument doc;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        doc.headerLines << QStringLiteral("version = 1");
        return doc;
    }
    QString currentSection;
    QList<QPair<QString, QString>> currentEntries;
    bool inSection = false;
    QTextStream in(&f);
    while (!in.atEnd()) {
        const QString raw = in.readLine();
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char(';')) || trimmed.startsWith(QLatin1Char('#'))) {
            if (!inSection && doc.headerLines.isEmpty()) {
                continue;
            }
            continue;
        }
        if (trimmed.startsWith(QLatin1Char('[')) && trimmed.endsWith(QLatin1Char(']'))) {
            if (inSection) {
                doc.sections.append({currentSection, currentEntries});
                currentEntries.clear();
            }
            currentSection = trimmed.mid(1, trimmed.size() - 2).trimmed();
            inSection = true;
            continue;
        }
        const qsizetype eq = trimmed.indexOf(QLatin1Char('='));
        if (eq > 0) {
            const QString k = trimmed.left(eq).trimmed();
            const QString v = trimmed.mid(eq + 1).trimmed();
            if (!inSection) {
                doc.headerLines << QStringLiteral("%1 = %2").arg(k, v);
            } else {
                currentEntries.append({k, v});
            }
        }
    }
    if (inSection) {
        doc.sections.append({currentSection, currentEntries});
    }
    if (doc.headerLines.isEmpty()) {
        doc.headerLines << QStringLiteral("version = 1");
    }
    return doc;
}

void setOrRemoveKey(QList<QPair<QString, QString>>& entries, const QString& key, const QString& value, bool remove = false) {
    for (qsizetype i = 0; i < entries.size(); ++i) {
        if (entries[i].first == key) {
            if (remove) {
                entries.removeAt(i);
            } else {
                entries[i].second = value;
            }
            return;
        }
    }
    if (!remove) {
        entries.append({key, value});
    }
}

bool writeIniDocument(const QString& path, const IniDocument& doc) {
    const QFileInfo fi(path);
    QDir().mkpath(fi.absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        return false;
    }
    QTextStream out(&f);
    for (const QString& hl : doc.headerLines) {
        out << hl << "\n";
    }
    for (const auto& sec : doc.sections) {
        out << "\n[" << sec.first << "]\n";
        for (const auto& kv : sec.second) {
            out << kv.first << " = " << kv.second << "\n";
        }
    }
    return true;
}

struct GgufHeaderMeta {
    std::string arch;
    uint32_t n_layers = 0;
    uint32_t n_experts = 0;
    uint32_t n_experts_used = 0;
    uint32_t n_ctx_train = 0;
    double avg_head_kv = 0.0;
    uint32_t key_length = 0;
    uint32_t value_length = 0;
    uint64_t shared_bytes = 0;
    uint64_t token_embd_bytes = 0;
    uint64_t dense_bytes = 0;
    uint64_t moe_bytes = 0;
    uint64_t ple_bytes = 0;
};

bool readGgufHeaderMeta(const std::string& path, GgufHeaderMeta& out) {
    out = {};
    std::error_code ec;
    const uint64_t file_size = std::filesystem::file_size(path, ec);
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;

    char magic[4]{};
    in.read(magic, 4);
    if (!in || std::memcmp(magic, "GGUF", 4) != 0) return false;

    auto readU32 = [&](uint32_t& v) -> bool {
        return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), 4));
    };
    auto readU64 = [&](uint64_t& v) -> bool {
        return static_cast<bool>(in.read(reinterpret_cast<char*>(&v), 8));
    };
    auto readStr = [&](std::string& s) -> bool {
        uint64_t len = 0;
        if (!readU64(len) || len > (1ULL << 20)) return false;
        s.resize(static_cast<size_t>(len));
        return len == 0 || static_cast<bool>(in.read(s.data(), static_cast<std::streamsize>(len)));
    };
    auto skipVal = [&](auto& self, uint32_t type) -> bool {
        switch (type) {
            case 0: case 1: case 7: in.seekg(1, std::ios::cur); return static_cast<bool>(in);
            case 2: case 3:         in.seekg(2, std::ios::cur); return static_cast<bool>(in);
            case 4: case 5: case 6: in.seekg(4, std::ios::cur); return static_cast<bool>(in);
            case 10: case 11: case 12: in.seekg(8, std::ios::cur); return static_cast<bool>(in);
            case 8: { std::string tmp; return readStr(tmp); }
            case 9: {
                uint32_t etype = 0; uint64_t cnt = 0;
                if (!readU32(etype) || !readU64(cnt) || cnt > (1ULL << 24)) return false;
                for (uint64_t i = 0; i < cnt; ++i) {
                    if (!self(self, etype)) return false;
                }
                return true;
            }
            default: return false;
        }
    };
    auto readScalarInt = [&](uint32_t t, uint32_t& v) -> bool {
        if (t == 4 || t == 5) {
            uint32_t x = 0;
            if (!readU32(x)) return false;
            v = x;
            return true;
        }
        if (t == 10 || t == 11) {
            uint64_t x = 0;
            if (!readU64(x)) return false;
            v = static_cast<uint32_t>(x);
            return true;
        }
        return false;
    };

    uint32_t version = 0;
    uint64_t tensor_count = 0;
    uint64_t kv_count = 0;
    if (!readU32(version) || version < 2 || version > 3) return false;
    if (!readU64(tensor_count) || !readU64(kv_count)) return false;

    const uint64_t limit = std::min<uint64_t>(kv_count, 4096);
    bool kv_ok = true;
    for (uint64_t i = 0; i < limit; ++i) {
        std::string key;
        uint32_t vtype = 0;
        if (!readStr(key) || !readU32(vtype)) { kv_ok = false; break; }
        auto readInt = [&](uint32_t& dst) -> bool {
            return readScalarInt(vtype, dst);
        };
        if (key == "general.architecture" && vtype == 8) {
            if (!readStr(out.arch)) { kv_ok = false; break; }
        } else if (key.ends_with(".block_count")) {
            if (!readInt(out.n_layers) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else if (key.ends_with(".expert_count")) {
            if (!readInt(out.n_experts) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else if (key.ends_with(".expert_used_count")) {
            if (!readInt(out.n_experts_used) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else if (key.ends_with(".context_length")) {
            if (!readInt(out.n_ctx_train) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else if (key.ends_with(".attention.head_count_kv")) {
            if (vtype == 9) {
                uint32_t etype = 0; uint64_t cnt = 0;
                if (!readU32(etype) || !readU64(cnt) || cnt > (1ULL << 16)) { kv_ok = false; break; }
                uint64_t sum = 0;
                for (uint64_t j = 0; j < cnt; ++j) {
                    uint32_t elem = 0;
                    if (!readScalarInt(etype, elem)) {
                        if (!skipVal(skipVal, etype)) { kv_ok = false; break; }
                    } else {
                        sum += elem;
                    }
                }
                if (!kv_ok) break;
                if (cnt > 0 && sum > 0) {
                    out.avg_head_kv = static_cast<double>(sum) / static_cast<double>(cnt);
                }
            } else {
                uint32_t val = 0;
                if (readInt(val)) {
                    out.avg_head_kv = static_cast<double>(val);
                } else if (!skipVal(skipVal, vtype)) {
                    kv_ok = false; break;
                }
            }
        } else if (key.ends_with(".attention.key_length")) {
            if (!readInt(out.key_length) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else if (key.ends_with(".attention.value_length")) {
            if (!readInt(out.value_length) && !skipVal(skipVal, vtype)) { kv_ok = false; break; }
        } else {
            if (!skipVal(skipVal, vtype)) { kv_ok = false; break; }
        }
    }

    if (kv_ok && kv_count <= limit && tensor_count > 0 && tensor_count <= 100000) {
        struct TensorSpan { uint64_t offset; std::string name; };
        std::vector<TensorSpan> spans;
        spans.reserve(static_cast<size_t>(tensor_count));
        bool t_ok = true;
        for (uint64_t i = 0; i < tensor_count; ++i) {
            std::string tname;
            uint32_t ndims = 0;
            uint32_t gtype = 0;
            uint64_t off = 0;
            if (!readStr(tname) || !readU32(ndims) || ndims > 16) { t_ok = false; break; }
            in.seekg(static_cast<std::streamoff>(ndims) * 8, std::ios::cur);
            if (!readU32(gtype) || !readU64(off)) { t_ok = false; break; }
            spans.push_back({off, std::move(tname)});
        }
        if (t_ok && !spans.empty()) {
            const uint64_t pos = static_cast<uint64_t>(in.tellg());
            const uint64_t data_start = ((pos + 31ULL) / 32ULL) * 32ULL;
            std::sort(spans.begin(), spans.end(), [](const TensorSpan& a, const TensorSpan& b) {
                return a.offset < b.offset;
            });
            for (size_t i = 0; i < spans.size(); ++i) {
                const uint64_t nxt = (i + 1 < spans.size())
                    ? spans[i + 1].offset
                    : (file_size > data_start ? file_size - data_start : spans[i].offset);
                const uint64_t sz = (nxt > spans[i].offset) ? (nxt - spans[i].offset) : 0;
                const std::string& nm = spans[i].name;
                if (nm.find("per_layer_") != std::string::npos) {
                    out.ple_bytes += sz;
                } else if (nm.rfind("token_embd", 0) == 0) {
                    out.token_embd_bytes += sz;
                } else if (nm.find(".ffn_") != std::string::npos && nm.find("_exps") != std::string::npos) {
                    out.moe_bytes += sz;
                } else if (nm.rfind("blk.", 0) == 0) {
                    out.dense_bytes += sz;
                } else {
                    out.shared_bytes += sz;
                }
            }
        }
    }
    return out.n_layers > 0;
}

uint64_t sumShardedModelBytes(const QString& modelPath) {
    if (modelPath.isEmpty()) return 0;
    std::error_code ec;
    const std::filesystem::path p(modelPath.toStdString());
    if (!std::filesystem::exists(p, ec)) return 0;
    const uint64_t first_sz = std::filesystem::file_size(p, ec);

    const QString fn = QFileInfo(modelPath).fileName();
    static const QRegularExpression shardRe(QStringLiteral("^(.+)-\\d{5}-of-(\\d{5})\\.gguf$"));
    const auto m = shardRe.match(fn);
    if (!m.hasMatch()) return first_sz;

    const QString prefix = m.captured(1);
    const QString totalStr = m.captured(2);
    const int totalShards = totalStr.toInt();
    if (totalShards <= 1) return first_sz;

    const QDir dir = QFileInfo(modelPath).dir();
    uint64_t sum = 0;
    for (int i = 1; i <= totalShards; ++i) {
        const QString shardPath = dir.filePath(
            QStringLiteral("%1-%2-of-%3.gguf")
                .arg(prefix)
                .arg(i, 5, 10, QLatin1Char('0'))
                .arg(totalStr));
        const uint64_t s = std::filesystem::file_size(shardPath.toStdString(), ec);
        if (!ec) sum += s;
    }
    return sum > 0 ? sum : first_sz;
}

uint64_t estimateExtraVramBytes(const QString& modelPath, const QMap<QString, QString>& extraKv) {
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;
    std::error_code ec;
    auto fileBytes = [&](const QString& p) -> uint64_t {
        if (p.isEmpty()) return 0;
        const uint64_t s = std::filesystem::file_size(p.toStdString(), ec);
        return ec ? 0 : s;
    };

    uint64_t mmproj_bytes = fileBytes(extraKv.value(QStringLiteral("mmproj")));
    uint64_t mtp_bytes = fileBytes(extraKv.value(QStringLiteral("model-draft")));
    if (mtp_bytes == 0) {
        mtp_bytes = fileBytes(extraKv.value(QStringLiteral("mtp")));
    }

    if (!modelPath.isEmpty() && (mmproj_bytes == 0 || mtp_bytes == 0)) {
        const QFileInfo mainFi(modelPath);
        const QString mainName = mainFi.fileName();
        const QDir dir = mainFi.dir();
        const QFileInfoList entries = dir.entryInfoList(QStringList{QStringLiteral("*.gguf")}, QDir::Files);
        for (const QFileInfo& fi : entries) {
            if (fi.fileName() == mainName) continue;
            const QString low = fi.fileName().toLower();
            if (mmproj_bytes == 0 && low.contains(QStringLiteral("mmproj"))) {
                mmproj_bytes = static_cast<uint64_t>(fi.size());
            } else if (mtp_bytes == 0 &&
                       (low.startsWith(QStringLiteral("mtp-")) ||
                        low.startsWith(QStringLiteral("dspark-")) ||
                        low.contains(QStringLiteral("draft")))) {
                mtp_bytes = static_cast<uint64_t>(fi.size());
            }
        }
    }

    uint64_t extra = mmproj_bytes + mtp_bytes;
    if (mmproj_bytes > 0) {
        extra += 64ULL * kMiB; // vision/audio encoder activation scratch
    }
    if (mtp_bytes > 0) {
        extra += 128ULL * kMiB; // draft/MTP KV & compute buffer overhead
    }
    return extra;
}

ciel::engine::ModelMemoryProfile estimateProfileFromFile(
    const QString& modelPath,
    const QString& modelId,
    int knownCtx,
    bool cmoeHint,
    const QMap<QString, QString>& extraKv
) {
    ciel::engine::ModelMemoryProfile prof;
    constexpr uint64_t kMiB = 1024ULL * 1024ULL;

    uint64_t file_bytes = sumShardedModelBytes(modelPath);
    if (file_bytes == 0) {
        file_bytes = 4096ULL * kMiB;
    }

    GgufHeaderMeta meta;
    const bool got_gguf = !modelPath.isEmpty() && readGgufHeaderMeta(modelPath.toStdString(), meta);

    const QString lower = (modelId + QLatin1Char(' ') + modelPath).toLower();
    const bool name_looks_moe = cmoeHint ||
                                lower.contains(QStringLiteral("moe")) ||
                                lower.contains(QStringLiteral("-a3b")) ||
                                lower.contains(QStringLiteral("-a4b")) ||
                                lower.contains(QStringLiteral("-a22b")) ||
                                lower.contains(QStringLiteral("mix")) ||
                                lower.contains(QStringLiteral("gpt-oss"));
    const bool is_moe = got_gguf ? (meta.n_experts > 1 || cmoeHint) : name_looks_moe;

    prof.arch = meta.arch;
    prof.n_layers = (got_gguf && meta.n_layers > 0) ? meta.n_layers : (is_moe ? 36 : 32);
    prof.n_expert = (got_gguf && meta.n_experts > 0) ? meta.n_experts : (is_moe ? 64 : 0);
    prof.n_expert_used = (got_gguf && meta.n_experts_used > 0) ? meta.n_experts_used : (is_moe ? 4 : 0);
    if (knownCtx > 0) {
        prof.n_ctx_train = static_cast<uint32_t>(knownCtx);
    } else if (got_gguf && meta.n_ctx_train > 0) {
        prof.n_ctx_train = meta.n_ctx_train;
    } else {
        prof.n_ctx_train = 65536;
    }
    prof.total_model_bytes = file_bytes;
    const QString plePath = extraKv.value(QStringLiteral("ple"));
    uint64_t extra_ple_bytes = 0;
    if (!plePath.isEmpty()) {
        std::error_code ec;
        const uint64_t sz = std::filesystem::file_size(plePath.toStdString(), ec);
        if (!ec && sz > 0) {
            extra_ple_bytes = sz;
            prof.total_model_bytes += sz;
        }
    }
    prof.extra_vram_bytes = estimateExtraVramBytes(modelPath, extraKv);

    if (got_gguf && meta.avg_head_kv > 0.0) {
        const uint32_t kdim = meta.key_length > 0 ? meta.key_length : 128;
        const uint32_t vdim = meta.value_length > 0 ? meta.value_length : kdim;
        const double total_kv_heads = meta.avg_head_kv * static_cast<double>(prof.n_layers);
        prof.kv_bytes_per_token_k_f16 = static_cast<uint64_t>(std::llround(2.0 * total_kv_heads * static_cast<double>(kdim)));
        prof.kv_bytes_per_token_v_f16 = static_cast<uint64_t>(std::llround(2.0 * total_kv_heads * static_cast<double>(vdim)));
        prof.kv_bytes_per_token_f16 = prof.kv_bytes_per_token_k_f16 + prof.kv_bytes_per_token_v_f16;
    } else {
        prof.kv_bytes_per_token_f16 = is_moe ? (64ULL * 1024ULL) : (128ULL * 1024ULL);
    }

    const uint64_t tensor_sum = meta.shared_bytes + meta.token_embd_bytes + meta.dense_bytes + meta.moe_bytes + meta.ple_bytes;
    if (got_gguf && tensor_sum > 0) {
        // Scale from first-shard tensor breakdown if the model is sharded across multiple files.
        const double scale = static_cast<double>(file_bytes) / static_cast<double>(tensor_sum);
        prof.shared_non_layer_bytes = static_cast<uint64_t>(static_cast<double>(meta.shared_bytes) * scale);
        prof.token_embd_bytes = static_cast<uint64_t>(static_cast<double>(meta.token_embd_bytes) * scale);
        prof.ple_bytes = static_cast<uint64_t>(static_cast<double>(meta.ple_bytes) * scale) + extra_ple_bytes;
        const uint64_t scaled_dense = static_cast<uint64_t>(static_cast<double>(meta.dense_bytes) * scale);
        const uint64_t scaled_moe = static_cast<uint64_t>(static_cast<double>(meta.moe_bytes) * scale);
        prof.per_layer_dense_bytes = std::max<uint64_t>(1ULL, scaled_dense / prof.n_layers);
        prof.per_layer_moe_exps_bytes = is_moe ? std::max<uint64_t>(1ULL, scaled_moe / prof.n_layers) : 0;
    } else {
        prof.shared_non_layer_bytes = std::min<uint64_t>(file_bytes / 12ULL, 640ULL * kMiB);
        const uint64_t layer_total = file_bytes > prof.shared_non_layer_bytes
            ? (file_bytes - prof.shared_non_layer_bytes)
            : file_bytes;
        if (is_moe) {
            const uint64_t dense_total = (layer_total * 18ULL) / 100ULL;
            const uint64_t moe_total = layer_total - dense_total;
            prof.per_layer_dense_bytes = std::max<uint64_t>(1ULL, dense_total / prof.n_layers);
            prof.per_layer_moe_exps_bytes = std::max<uint64_t>(1ULL, moe_total / prof.n_layers);
        } else {
            prof.per_layer_dense_bytes = std::max<uint64_t>(1ULL, layer_total / prof.n_layers);
            prof.per_layer_moe_exps_bytes = 0;
        }
        prof.ple_bytes += extra_ple_bytes;
    }
    return prof;
}

} // namespace

ModelSettingsPage::ModelSettingsPage(ThemeManager* theme, QWidget* parent)
    : QWidget(parent)
    , theme_(theme) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* inner = new QWidget(scroll);
    auto* center_lay = new QHBoxLayout(inner);
    center_lay->setContentsMargins(24, 24, 24, 36);

    auto* col = new QWidget(inner);
    col->setMaximumWidth(700);
    auto* col_lay = new QVBoxLayout(col);
    col_lay->setContentsMargins(0, 0, 0, 0);
    col_lay->setSpacing(18);

    // Header
    auto* top_row = new QHBoxLayout();
    back_btn_ = new QPushButton(QStringLiteral("← Back to Chat"), col);
    back_btn_->setCursor(Qt::PointingHandCursor);
    connect(back_btn_, &QPushButton::clicked, this, &ModelSettingsPage::backRequested);
    top_row->addWidget(back_btn_);
    top_row->addStretch(1);
    col_lay->addLayout(top_row);

    title_label_ = new QLabel(QStringLiteral("Model Settings & Fit Planner"), col);
    col_lay->addWidget(title_label_);

    subtitle_label_ = new QLabel(
        QStringLiteral("Configure per-model KV cache types, minimum fit context (-fitc), fit target, load mode, and MoE cache (-cmoe)."),
        col);
    subtitle_label_->setWordWrap(true);
    col_lay->addWidget(subtitle_label_);

    preset_path_label_ = new QLabel(col);
    preset_path_label_->setWordWrap(true);
    col_lay->addWidget(preset_path_label_);

    auto makeSection = [&](const QString& title) -> QFormLayout* {
        auto* card = new QFrame(col);
        card->setProperty("settingsCard", true);
        auto* v = new QVBoxLayout(card);
        v->setContentsMargins(16, 14, 16, 14);
        v->setSpacing(10);
        auto* lbl = new QLabel(title, card);
        lbl->setProperty("sectionTitle", true);
        v->addWidget(lbl);
        auto* form = new QFormLayout();
        form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        form->setHorizontalSpacing(14);
        form->setVerticalSpacing(10);
        v->addLayout(form);
        col_lay->addWidget(card);
        return form;
    };

    // Target model
    auto* model_form = makeSection(QStringLiteral("Target Model"));
    model_combo_ = new QComboBox(col);
    connect(model_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &ModelSettingsPage::onModelSelectionChanged);
    model_form->addRow(QStringLiteral("Model"), model_combo_);

    auto makePathRow = [&](QFormLayout* form,
                           const QString& label,
                           QLineEdit*& editOut,
                           QPushButton*& btnOut,
                           const QString& placeholder,
                           const QString& dialogTitle) {
        auto* row = new QWidget(col);
        auto* lay = new QHBoxLayout(row);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(6);
        editOut = new QLineEdit(row);
        editOut->setPlaceholderText(placeholder);
        btnOut = new QPushButton(QStringLiteral("Browse..."), row);
        connect(btnOut, &QPushButton::clicked, this, [this, editOut, dialogTitle]() {
            QString start;
            if (!editOut->text().trimmed().isEmpty()) {
                start = QFileInfo(editOut->text().trimmed()).absolutePath();
            } else if (model_path_edit_ && !model_path_edit_->text().trimmed().isEmpty()) {
                start = QFileInfo(model_path_edit_->text().trimmed()).absolutePath();
            } else {
                start = QString::fromStdString(config_.models_dir.empty() ? ciel::default_models_dir() : config_.models_dir);
            }
            const QString picked = QFileDialog::getOpenFileName(
                this, dialogTitle, start, QStringLiteral("GGUF Models (*.gguf);;All Files (*)"));
            if (!picked.isEmpty()) {
                editOut->setText(picked);
            }
        });
        lay->addWidget(editOut, 1);
        lay->addWidget(btnOut);
        form->addRow(label, row);
    };

    makePathRow(model_form,
                QStringLiteral("Model Path"),
                model_path_edit_,
                model_path_browse_btn_,
                QStringLiteral("/path/to/model.gguf (auto from models dir if empty)"),
                QStringLiteral("Select Model GGUF"));
    makePathRow(model_form,
                QStringLiteral("PLE Path (--ple)"),
                ple_path_edit_,
                ple_path_browse_btn_,
                QStringLiteral("/path/to/ple.gguf (optional PLE / extra shard)"),
                QStringLiteral("Select PLE / Shard GGUF"));
    makePathRow(model_form,
                QStringLiteral("mmproj Path (--mmproj)"),
                mmproj_path_edit_,
                mmproj_path_browse_btn_,
                QStringLiteral("/path/to/mmproj.gguf (optional vision / audio projector)"),
                QStringLiteral("Select mmproj GGUF"));
    makePathRow(model_form,
                QStringLiteral("MTP / Draft Path (-md)"),
                mtp_path_edit_,
                mtp_path_browse_btn_,
                QStringLiteral("/path/to/mtp.gguf (optional MTP / draft model)"),
                QStringLiteral("Select MTP / Draft GGUF"));

    // KV Cache & Context
    auto* kv_form = makeSection(QStringLiteral("KV Cache & Context Fitting"));
    kv_k_combo_ = new QComboBox(col);
    kv_v_combo_ = new QComboBox(col);
    kv_k_combo_->addItem(QStringLiteral("Auto"), QStringLiteral("auto"));
    kv_v_combo_->addItem(QStringLiteral("Auto"), QStringLiteral("auto"));
    for (const auto kv : ciel::engine::supported_kv_cache_types()) {
        const QString name = QString::fromLatin1(ciel::engine::kv_cache_type_name(kv));
        kv_k_combo_->addItem(name, name);
        kv_v_combo_->addItem(name, name);
    }
    kv_form->addRow(QStringLiteral("KV Cache Type K (-ctk)"), kv_k_combo_);
    kv_form->addRow(QStringLiteral("KV Cache Type V (-ctv)"), kv_v_combo_);

    ctx_spin_ = new QSpinBox(col);
    ctx_spin_->setRange(0, 1048576);
    ctx_spin_->setSingleStep(1024);
    ctx_spin_->setSpecialValueText(QStringLiteral("Auto (FitPlanner)"));
    kv_form->addRow(QStringLiteral("Context Length (-c)"), ctx_spin_);

    fit_ctx_spin_ = new QSpinBox(col);
    fit_ctx_spin_->setRange(512, 262144);
    fit_ctx_spin_->setSingleStep(512);
    fit_ctx_spin_->setValue(4096);
    kv_form->addRow(QStringLiteral("Minimum Fit Context (-fitc)"), fit_ctx_spin_);

    fit_target_spin_ = new QSpinBox(col);
    fit_target_spin_->setRange(0, 32768);
    fit_target_spin_->setSingleStep(64);
    fit_target_spin_->setSuffix(QStringLiteral(" MiB"));
    fit_target_spin_->setValue(500);
    kv_form->addRow(QStringLiteral("Fit Target Headroom (-fitt)"), fit_target_spin_);

    fit_check_ = new QCheckBox(QStringLiteral("Allow llama.cpp runtime --fit"), col);
    fit_check_->setChecked(true);
    kv_form->addRow(QString(), fit_check_);

    // Offload & Loading
    auto* load_form = makeSection(QStringLiteral("Memory, Offload & MoE Cache"));
    load_mode_combo_ = new QComboBox(col);
    for (const QString& m : {QStringLiteral("auto"), QStringLiteral("none"), QStringLiteral("mmap"),
                             QStringLiteral("mlock"), QStringLiteral("mmap+mlock"), QStringLiteral("dio")}) {
        load_mode_combo_->addItem(m, m);
    }
    load_form->addRow(QStringLiteral("Load Mode (--load-mode)"), load_mode_combo_);

    ngl_spin_ = new QSpinBox(col);
    ngl_spin_->setRange(-1, 256);
    ngl_spin_->setSpecialValueText(QStringLiteral("Auto (-1)"));
    ngl_spin_->setValue(-1);
    load_form->addRow(QStringLiteral("GPU Layers (-ngl)"), ngl_spin_);

    cmoe_check_ = new QCheckBox(QStringLiteral("Keep MoE experts in CPU RAM (-cmoe)"), col);
    load_form->addRow(QString(), cmoe_check_);

    moe_cache_spin_ = new QSpinBox(col);
    moe_cache_spin_->setRange(0, 131072);
    moe_cache_spin_->setSingleStep(128);
    moe_cache_spin_->setSuffix(QStringLiteral(" MiB"));
    moe_cache_spin_->setSpecialValueText(QStringLiteral("Disabled (0)"));
    load_form->addRow(QStringLiteral("MoE GPU Cache (--moe-cache-mib)"), moe_cache_spin_);

    fit_summary_label_ = new QLabel(QStringLiteral("Click \"Calculate Fit\" to compute optimal GPU layers, context, and MoE cache from your selected KV types."), col);
    fit_summary_label_->setWordWrap(true);
    load_form->addRow(QStringLiteral("Calculated Plan"), fit_summary_label_);

    // Action buttons
    auto* btn_row = new QHBoxLayout();
    calc_fit_btn_ = new QPushButton(QStringLiteral("Calculate Fit"), col);
    calc_fit_btn_->setCursor(Qt::PointingHandCursor);
    connect(calc_fit_btn_, &QPushButton::clicked, this, &ModelSettingsPage::onCalculateFitClicked);

    reset_btn_ = new QPushButton(QStringLiteral("Reset Defaults"), col);
    reset_btn_->setCursor(Qt::PointingHandCursor);
    connect(reset_btn_, &QPushButton::clicked, this, &ModelSettingsPage::onResetClicked);

    save_btn_ = new QPushButton(QStringLiteral("Save Model Preset"), col);
    save_btn_->setCursor(Qt::PointingHandCursor);
    connect(save_btn_, &QPushButton::clicked, this, &ModelSettingsPage::onSaveClicked);

    btn_row->addWidget(calc_fit_btn_);
    btn_row->addWidget(reset_btn_);
    btn_row->addStretch(1);
    btn_row->addWidget(save_btn_);
    col_lay->addLayout(btn_row);

    center_lay->addStretch(1);
    center_lay->addWidget(col, 1);
    center_lay->addStretch(1);

    scroll->setWidget(inner);
    root->addWidget(scroll);

    connect(theme_, &ThemeManager::themeChanged, this, &ModelSettingsPage::applyTheme);
    applyTheme();
}

QString ModelSettingsPage::defaultManagedPresetPath() {
    const QString dataDir = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    return QDir(dataDir).filePath(QStringLiteral("ciel/model_presets.ini"));
}

QString ModelSettingsPage::activePresetPath(const ciel::Config& cfg) {
    if (cfg.override_auto_fit_with_llama_configs && !cfg.llama_preset_path.empty()) {
        return QString::fromStdString(cfg.llama_preset_path);
    }
    return defaultManagedPresetPath();
}

void ModelSettingsPage::setConfig(const ciel::Config& cfg) {
    config_ = cfg;
    const QString path = activePresetPath(config_);
    preset_path_label_->setText(QStringLiteral("Preset file: %1").arg(path));
    loadPresetFile();
    if (!current_model_id_.isEmpty()) {
        populateFieldsForModel(current_model_id_);
    }
}

void ModelSettingsPage::setModels(const QVector<ModelItem>& models) {
    models_ = models;
    const QString prev = current_model_id_;
    model_combo_->blockSignals(true);
    model_combo_->clear();
    for (const auto& m : models_) {
        const QString label = m.displayName.isEmpty() ? m.id : m.displayName;
        model_combo_->addItem(label, m.id);
    }
    int idx = -1;
    if (!prev.isEmpty()) {
        idx = model_combo_->findData(prev);
    }
    if (idx < 0 && model_combo_->count() > 0) {
        idx = 0;
    }
    if (idx >= 0) {
        model_combo_->setCurrentIndex(idx);
        current_model_id_ = model_combo_->itemData(idx).toString();
    }
    model_combo_->blockSignals(false);
    if (!current_model_id_.isEmpty() && prev != current_model_id_) {
        populateFieldsForModel(current_model_id_);
    }
}

void ModelSettingsPage::selectModel(const QString& modelId) {
    if (modelId.isEmpty()) return;
    int idx = model_combo_->findData(modelId);
    if (idx < 0) {
        for (int i = 0; i < model_combo_->count(); ++i) {
            if (model_combo_->itemText(i) == modelId) {
                idx = i;
                break;
            }
        }
    }
    if (idx >= 0) {
        model_combo_->setCurrentIndex(idx);
    }
}

void ModelSettingsPage::loadPresetFile() {
    presets_.clear();
    const IniDocument doc = parseIniDocument(activePresetPath(config_));
    for (const auto& sec : doc.sections) {
        if (sec.first == QLatin1String("*")) continue;
        ModelPresetEntry entry;
        entry.modelId = sec.first;
        for (const auto& kv : sec.second) {
            const QString& k = kv.first;
            const QString& v = kv.second;
            if (k == QLatin1String("model")) entry.modelPath = v;
            else if (k == QLatin1String("ctk")) entry.kvTypeK = v;
            else if (k == QLatin1String("ctv")) entry.kvTypeV = v;
            else if (k == QLatin1String("c")) entry.contextLength = v.toInt();
            else if (k == QLatin1String("fit-ctx") || k == QLatin1String("fitc")) entry.minFitContext = v.toInt();
            else if (k == QLatin1String("fit-target") || k == QLatin1String("fitt")) entry.fitTargetMib = v.toInt();
            else if (k == QLatin1String("load-mode")) entry.loadMode = v;
            else if (k == QLatin1String("n-gpu-layers")) entry.nGpuLayers = v.toInt();
            else if (k == QLatin1String("cmoe")) entry.cpuMoe = parseBoolFlag(v);
            else if (k == QLatin1String("moe-cache-mib")) entry.moeCacheMib = v.toInt();
            else if (k == QLatin1String("fit")) entry.fitEnabled = parseBoolFlag(v);
            else if (k == QLatin1String("mmproj")) entry.mmprojPath = v;
            else if (k == QLatin1String("model-draft") || k == QLatin1String("mtp")) entry.draftModelPath = v;
            else if (k == QLatin1String("ple") || k == QLatin1String("shard")) entry.plePath = v;
        }
        presets_.insert(entry.modelId, entry);
    }
}

QString ModelSettingsPage::resolveModelPath(const QString& modelId) const {
    if (presets_.contains(modelId) && !presets_.value(modelId).modelPath.isEmpty()) {
        return presets_.value(modelId).modelPath;
    }
    for (const auto& m : models_) {
        if ((m.id == modelId || m.displayName == modelId) && !m.localPath.isEmpty()) {
            return m.localPath;
        }
    }
    std::string dir = config_.models_dir.empty() ? ciel::default_models_dir() : config_.models_dir;
    if (config_.models_dir.empty() && !config_.llama_env_path.empty()) {
        QFile envf(QString::fromStdString(config_.llama_env_path));
        if (envf.open(QIODevice::ReadOnly | QIODevice::Text)) {
            while (!envf.atEnd()) {
                const QString line = QString::fromUtf8(envf.readLine()).trimmed();
                if (line.startsWith(QLatin1String("LLAMA_ARG_MODELS_DIR="))) {
                    const QString val = line.mid(21).trimmed();
                    if (!val.isEmpty()) dir = val.toStdString();
                    break;
                }
            }
        }
    }
    const auto scanned = ciel::engine::scan_local_gguf_models(dir);
    for (const auto& g : scanned) {
        const QString hint = QString::fromStdString(g.repo_hint);
        const QString fname = QString::fromStdString(g.filename);
        if (hint == modelId || fname == modelId || QFileInfo(fname).completeBaseName() == modelId) {
            return QString::fromStdString(g.path);
        }
    }
    return QString();
}

void ModelSettingsPage::populateFieldsForModel(const QString& modelId) {
    current_model_id_ = modelId;
    ModelPresetEntry e = presets_.value(modelId);
    if (e.modelId.isEmpty()) {
        e.modelId = modelId;
        for (const auto& m : models_) {
            if (m.id == modelId && !m.displayName.isEmpty() && presets_.contains(m.displayName)) {
                e = presets_.value(m.displayName);
                break;
            }
        }
    }

    model_path_edit_->setText(e.modelPath);
    if (e.modelPath.isEmpty()) {
        const QString resolved = resolveModelPath(modelId);
        model_path_edit_->setPlaceholderText(resolved.isEmpty()
            ? QStringLiteral("/path/to/model.gguf (auto from models dir if empty)")
            : resolved);
    }
    ple_path_edit_->setText(e.plePath);
    mmproj_path_edit_->setText(e.mmprojPath);
    mtp_path_edit_->setText(e.draftModelPath);
    const int ki = kv_k_combo_->findData(e.kvTypeK.toLower());
    kv_k_combo_->setCurrentIndex(ki >= 0 ? ki : 0);
    const int vi = kv_v_combo_->findData(e.kvTypeV.toLower());
    kv_v_combo_->setCurrentIndex(vi >= 0 ? vi : 0);
    ctx_spin_->setValue(std::max(0, e.contextLength));
    fit_ctx_spin_->setValue(std::clamp(e.minFitContext > 0 ? e.minFitContext : 4096, 512, 262144));
    fit_target_spin_->setValue(std::clamp(e.fitTargetMib >= 0 ? e.fitTargetMib : 500, 0, 32768));
    const int li = load_mode_combo_->findData(e.loadMode.toLower());
    load_mode_combo_->setCurrentIndex(li >= 0 ? li : 1); // default "none"
    ngl_spin_->setValue(e.nGpuLayers);
    cmoe_check_->setChecked(e.cpuMoe);
    moe_cache_spin_->setValue(std::max(0, e.moeCacheMib));
    fit_check_->setChecked(e.fitEnabled);
}

ModelPresetEntry ModelSettingsPage::collectFieldsForModel(const QString& modelId) const {
    ModelPresetEntry e;
    e.modelId = modelId;
    e.modelPath = model_path_edit_->text().trimmed();
    e.plePath = ple_path_edit_->text().trimmed();
    e.mmprojPath = mmproj_path_edit_->text().trimmed();
    e.draftModelPath = mtp_path_edit_->text().trimmed();
    e.kvTypeK = kv_k_combo_->currentData().toString();
    e.kvTypeV = kv_v_combo_->currentData().toString();
    e.contextLength = ctx_spin_->value();
    e.minFitContext = fit_ctx_spin_->value();
    e.fitTargetMib = fit_target_spin_->value();
    e.loadMode = load_mode_combo_->currentData().toString();
    e.nGpuLayers = ngl_spin_->value();
    e.cpuMoe = cmoe_check_->isChecked();
    e.moeCacheMib = moe_cache_spin_->value();
    e.fitEnabled = fit_check_->isChecked();
    return e;
}

void ModelSettingsPage::onModelSelectionChanged(int index) {
    if (index < 0) return;
    populateFieldsForModel(model_combo_->itemData(index).toString());
}

void ModelSettingsPage::onCalculateFitClicked() {
    if (current_model_id_.isEmpty()) return;
    QString path = model_path_edit_->text().trimmed();
    if (path.isEmpty()) {
        path = resolveModelPath(current_model_id_);
    }

    int known_ctx = ctx_spin_->value();
    if (known_ctx <= 0) {
        for (const auto& m : models_) {
            if (m.id == current_model_id_ && m.contextLength > 0) {
                known_ctx = m.contextLength;
                break;
            }
        }
    }

    const QString plePath = ple_path_edit_->text().trimmed();
    const QString mmprojPath = mmproj_path_edit_->text().trimmed();
    const QString mtpPath = mtp_path_edit_->text().trimmed();
    QMap<QString, QString> extra_kv;
    if (!plePath.isEmpty()) extra_kv.insert(QStringLiteral("ple"), plePath);
    if (!mmprojPath.isEmpty()) extra_kv.insert(QStringLiteral("mmproj"), mmprojPath);
    if (!mtpPath.isEmpty()) extra_kv.insert(QStringLiteral("model-draft"), mtpPath);
    const auto profile = estimateProfileFromFile(path, current_model_id_, known_ctx, cmoe_check_->isChecked(), extra_kv);
    const auto hw = ciel::engine::probe_hardware(path.toStdString());

    ciel::engine::FitPreferences prefs;
    prefs.requested_n_ctx = (ctx_spin_->value() < fit_ctx_spin_->value()) ? 0 : ctx_spin_->value();
    prefs.min_n_ctx = fit_ctx_spin_->value();
    prefs.fit_target_mib = fit_target_spin_->value();
    prefs.requested_n_gpu_layers = ngl_spin_->value();
    prefs.load_mode = load_mode_combo_->currentData().toString().toStdString();
    prefs.prefer_cmoe_cache = true;
    if (const auto qk = ciel::engine::parse_kv_cache_type(kv_k_combo_->currentData().toString().toStdString())) {
        prefs.kv_type_k = *qk;
    }
    if (const auto qv = ciel::engine::parse_kv_cache_type(kv_v_combo_->currentData().toString().toStdString())) {
        prefs.kv_type_v = *qv;
    }

    const ciel::engine::FitPlan plan = ciel::engine::compute_fit_plan(hw, profile, prefs);

    const QString hostBin = findLlamaHostBinaryForMeasure();
    if (!hostBin.isEmpty() && !path.isEmpty() && QFileInfo::exists(path)) {
        const bool isMoe = (profile.n_expert > 1 || cmoe_check_->isChecked());
        const bool useCmoe = isMoe; // Priority: GPU attention + CPU MoE + LRU cache
        const QString kvK = QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_k));
        const QString kvV = QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_v));
        const int startCtx = (ctx_spin_->value() >= fit_ctx_spin_->value()) ? ctx_spin_->value() : plan.n_ctx;
        startLlamaMeasure(
            hostBin, path, plePath, current_model_id_,
            startCtx, std::max(512, fit_ctx_spin_->value()), fit_target_spin_->value(),
            kvK, kvV, isMoe, useCmoe, profile.n_layers, profile.extra_vram_bytes, plan, 0);
        return;
    }

    applyFitPlanToUi(plan, QStringLiteral("GGUF estimate"));
}

void ModelSettingsPage::applyFitPlanToUi(const ciel::engine::FitPlan& plan, const QString& sourceTag) {
    ctx_spin_->setValue(plan.n_ctx);
    ngl_spin_->setValue(plan.n_gpu_layers);
    cmoe_check_->setChecked(plan.cpu_moe_all);
    moe_cache_spin_->setValue(static_cast<int>(plan.moe_cache_mib));
    fit_check_->setChecked(false);

    if (kv_k_combo_->currentData().toString() == QLatin1String("auto")) {
        const int ki = kv_k_combo_->findData(QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_k)));
        if (ki >= 0) kv_k_combo_->setCurrentIndex(ki);
    }
    if (kv_v_combo_->currentData().toString() == QLatin1String("auto")) {
        const int vi = kv_v_combo_->findData(QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_v)));
        if (vi >= 0) kv_v_combo_->setCurrentIndex(vi);
    }

    const double vram_gib = static_cast<double>(plan.estimated_vram_bytes) / (1024.0 * 1024.0 * 1024.0);
    const double ram_gib = static_cast<double>(plan.estimated_ram_bytes) / (1024.0 * 1024.0 * 1024.0);
    fit_summary_label_->setText(
        QStringLiteral("%1 (%2) · -ngl %3 · -c %4 · KV %5/%6 · %7%8 · Est. VRAM %9 GiB, RAM %10 GiB")
            .arg(QString::fromStdString(plan.mode_label), sourceTag)
            .arg(plan.n_gpu_layers)
            .arg(plan.n_ctx)
            .arg(QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_k)),
                 QString::fromLatin1(ciel::engine::kv_cache_type_name(plan.kv_type_v)))
            .arg(plan.cpu_moe_all ? QStringLiteral("-cmoe") : QStringLiteral("dense/gpu"))
            .arg(plan.moe_cache_mib > 0 ? QStringLiteral(" (--moe-cache-mib %1)").arg(plan.moe_cache_mib) : QString())
            .arg(vram_gib, 0, 'f', 1)
            .arg(ram_gib, 0, 'f', 1));
}

void ModelSettingsPage::startLlamaMeasure(
    const QString& hostBin,
    const QString& modelPath,
    const QString& plePath,
    const QString& targetModelId,
    int targetCtx,
    int minCtx,
    int fitTargetMib,
    const QString& kvK,
    const QString& kvV,
    bool isMoe,
    bool useCmoe,
    uint32_t nLayers,
    uint64_t extraVramBytes,
    const ciel::engine::FitPlan& fallbackPlan,
    int attempt
) {
    if (measure_proc_) {
        measure_proc_->disconnect(this);
        measure_proc_->kill();
        measure_proc_->deleteLater();
        measure_proc_ = nullptr;
    }

    calc_fit_btn_->setEnabled(false);
    calc_fit_btn_->setText(QStringLiteral("Measuring…"));
    fit_summary_label_->setText(
        QStringLiteral("Measuring preload memory via llama.cpp at -c %1 (KV %2/%3)…")
            .arg(targetCtx).arg(kvK, kvV));

    auto* proc = new QProcess(this);
    measure_proc_ = proc;

    QStringList args = {
        QStringLiteral("--ciel-measure-memory"),
        QStringLiteral("-m"), modelPath,
        QStringLiteral("-c"), QString::number(targetCtx),
        QStringLiteral("-ngl"), QStringLiteral("999"),
        QStringLiteral("-ctk"), kvK,
        QStringLiteral("-ctv"), kvV,
        QStringLiteral("--flash-attn"), QStringLiteral("on"),
        QStringLiteral("-np"), QStringLiteral("1"),
    };
    if (!plePath.isEmpty()) {
        args << QStringLiteral("--ple") << plePath;
    }
    if (!plePath.isEmpty() || fallbackPlan.ple_on_cpu_mmap) {
        args << QStringLiteral("--lazy-mode") << QStringLiteral("on");
    }
    if (useCmoe) {
        args << QStringLiteral("-cmoe");
    }

    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, proc, hostBin, modelPath, plePath, targetModelId, targetCtx, minCtx, fitTargetMib,
             kvK, kvV, isMoe, useCmoe, nLayers, extraVramBytes, fallbackPlan, attempt](int exitCode, QProcess::ExitStatus) {
        const QByteArray rawOut = proc->readAllStandardOutput();
        if (measure_proc_ == proc) {
            measure_proc_ = nullptr;
        }
        proc->deleteLater();

        if (current_model_id_ != targetModelId) {
            calc_fit_btn_->setEnabled(true);
            calc_fit_btn_->setText(QStringLiteral("Calculate Fit"));
            return;
        }

        QJsonObject measured;
        const QList<QByteArray> lines = rawOut.split('\n');
        for (const QByteArray& line : lines) {
            if (line.startsWith("CIEL_MEASURE_JSON=")) {
                const QJsonDocument doc = QJsonDocument::fromJson(line.mid(18).trimmed());
                if (doc.isObject()) {
                    measured = doc.object();
                }
            }
        }

        if (exitCode != 0 || !measured.value(QStringLiteral("ok")).toBool(false)) {
            calc_fit_btn_->setEnabled(true);
            calc_fit_btn_->setText(QStringLiteral("Calculate Fit"));
            applyFitPlanToUi(fallbackPlan, QStringLiteral("GGUF estimate"));
            return;
        }

        constexpr uint64_t kMiB = 1024ULL * 1024ULL;
        uint64_t devFree = 0, devModel = 0, devContext = 0, devCompute = 0;
        uint64_t hostModel = 0, hostCompute = 0;
        bool hasDevice = false;

        const QJsonArray rows = measured.value(QStringLiteral("rows")).toArray();
        for (const QJsonValue& rv : rows) {
            const QJsonObject r = rv.toObject();
            const QString kind = r.value(QStringLiteral("kind")).toString();
            if (kind == QLatin1String("device")) {
                hasDevice = true;
                devFree += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("free")).toInteger()));
                devModel += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("model")).toInteger()));
                devContext += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("context")).toInteger()));
                devCompute += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("compute")).toInteger()));
            } else if (kind == QLatin1String("host")) {
                hostModel += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("model")).toInteger()));
                hostCompute += static_cast<uint64_t>(std::max<qint64>(0, r.value(QStringLiteral("compute")).toInteger()));
            }
        }

        if (!hasDevice || devFree == 0) {
            calc_fit_btn_->setEnabled(true);
            calc_fit_btn_->setText(QStringLiteral("Calculate Fit"));
            applyFitPlanToUi(fallbackPlan, QStringLiteral("GGUF estimate"));
            return;
        }

        const uint64_t reserve = (static_cast<uint64_t>(std::max(0, fitTargetMib)) * kMiB) + extraVramBytes;
        const uint64_t vramBudget = (devFree > reserve) ? (devFree - reserve) : 0;
        const uint64_t vramNeeded = devModel + devContext + devCompute;
        const int measuredCtx = measured.value(QStringLiteral("n_ctx")).toInt(targetCtx);

        // Priority 1: Context first — if VRAM needed exceeds budget and ctx > minCtx, reduce ctx and re-measure.
        if (vramNeeded > vramBudget && measuredCtx > minCtx && attempt < 3) {
            const int nextCtx = std::max(minCtx, measuredCtx / 2);
            if (nextCtx < measuredCtx) {
                startLlamaMeasure(
                    hostBin, modelPath, plePath, targetModelId,
                    nextCtx, minCtx, fitTargetMib,
                    kvK, kvV, isMoe, useCmoe, nLayers, extraVramBytes, fallbackPlan, attempt + 1);
                return;
            }
        }

        calc_fit_btn_->setEnabled(true);
        calc_fit_btn_->setText(QStringLiteral("Calculate Fit"));

        ciel::engine::FitPlan plan = fallbackPlan;
        plan.n_ctx = measuredCtx;
        if (const auto qk = ciel::engine::parse_kv_cache_type(kvK.toStdString())) plan.kv_type_k = *qk;
        if (const auto qv = ciel::engine::parse_kv_cache_type(kvV.toStdString())) plan.kv_type_v = *qv;
        plan.kv_quant = plan.kv_type_k;

        if (vramNeeded <= vramBudget) {
            plan.n_gpu_layers = static_cast<int>(nLayers);
            plan.cpu_moe_all = (isMoe && useCmoe);
            if (plan.cpu_moe_all) {
                const uint64_t remForMoe = vramBudget - vramNeeded;
                const uint64_t cap = hostModel > 0 ? std::min(remForMoe, hostModel) : remForMoe;
                plan.moe_cache_mib = (cap / kMiB / 64ULL) * 64ULL;
                plan.mode_label = plan.moe_cache_mib > 0 ? "GPU Attention + CPU MoE Cache" : "GPU Attention + CPU MoE";
            } else {
                plan.moe_cache_mib = 0;
                plan.mode_label = "Full GPU";
            }
            plan.estimated_vram_bytes = vramNeeded + extraVramBytes + (plan.moe_cache_mib * kMiB);
            plan.estimated_ram_bytes = hostModel + hostCompute;
        } else {
            // Dense + context + compute exceeds VRAM even at minCtx: keep ctx and scale -ngl down.
            plan.cpu_moe_all = isMoe;
            plan.moe_cache_mib = 0;
            const uint64_t nonModel = devContext + devCompute;
            if (vramBudget > nonModel && devModel > 0 && nLayers > 0) {
                const uint64_t availForModel = vramBudget - nonModel;
                const uint32_t ngl = static_cast<uint32_t>(
                    std::min<uint64_t>(nLayers, (availForModel * nLayers) / devModel));
                plan.n_gpu_layers = static_cast<int>(ngl);
                plan.estimated_vram_bytes = nonModel + extraVramBytes + ((devModel * ngl) / nLayers);
                plan.estimated_ram_bytes = hostModel + hostCompute + (devModel - ((devModel * ngl) / nLayers));
                plan.mode_label = "Hybrid GPU/CPU";
            } else {
                plan.n_gpu_layers = 0;
                plan.estimated_vram_bytes = 0;
                plan.estimated_ram_bytes = hostModel + hostCompute + devModel + devContext;
                plan.mode_label = "CPU Fallback";
            }
        }

        applyFitPlanToUi(plan, QStringLiteral("llama.cpp measured"));
    });

    proc->start(hostBin, args);
}

void ModelSettingsPage::onResetClicked() {
    if (current_model_id_.isEmpty()) return;
    presets_.remove(current_model_id_);
    populateFieldsForModel(current_model_id_);
    fit_summary_label_->setText(QStringLiteral("Reset fields to defaults. Click \"Save Model Preset\" to persist."));
}

void ModelSettingsPage::onSaveClicked() {
    if (current_model_id_.isEmpty()) return;
    QString section_name = current_model_id_;
    for (const auto& m : models_) {
        if (m.id == current_model_id_ && !m.displayName.isEmpty()) {
            section_name = m.displayName;
            break;
        }
    }

    const ModelPresetEntry e = collectFieldsForModel(section_name);
    presets_.insert(section_name, e);

    const QString path = activePresetPath(config_);
    IniDocument doc = parseIniDocument(path);

    int sec_idx = -1;
    for (int i = 0; i < doc.sections.size(); ++i) {
        if (doc.sections[i].first == section_name || doc.sections[i].first == current_model_id_) {
            sec_idx = i;
            break;
        }
    }
    if (sec_idx < 0) {
        doc.sections.append({section_name, {}});
        sec_idx = doc.sections.size() - 1;
    }
    auto& entries = doc.sections[sec_idx].second;
    setOrRemoveKey(entries, QStringLiteral("model"), e.modelPath, e.modelPath.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("ple"), e.plePath, e.plePath.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("lazy-mode"), QStringLiteral("on"), e.plePath.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("mmproj"), e.mmprojPath, e.mmprojPath.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("model-draft"), e.draftModelPath, e.draftModelPath.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("mtp"), QString(), true);
    setOrRemoveKey(entries, QStringLiteral("ctk"), e.kvTypeK, e.kvTypeK == QLatin1String("auto"));
    setOrRemoveKey(entries, QStringLiteral("ctv"), e.kvTypeV, e.kvTypeV == QLatin1String("auto"));
    setOrRemoveKey(entries, QStringLiteral("c"), QString::number(e.contextLength), e.contextLength <= 0);
    setOrRemoveKey(entries, QStringLiteral("fit-ctx"), QString::number(e.minFitContext), e.minFitContext <= 0);
    setOrRemoveKey(entries, QStringLiteral("fit-target"), QString::number(e.fitTargetMib), e.fitTargetMib < 0);
    setOrRemoveKey(entries, QStringLiteral("load-mode"), e.loadMode, e.loadMode.isEmpty());
    setOrRemoveKey(entries, QStringLiteral("n-gpu-layers"), QString::number(e.nGpuLayers), e.nGpuLayers < 0);
    setOrRemoveKey(entries, QStringLiteral("cmoe"), QStringLiteral("true"), !e.cpuMoe);
    setOrRemoveKey(entries, QStringLiteral("moe-cache-mib"), QString::number(e.moeCacheMib), e.moeCacheMib <= 0);
    setOrRemoveKey(entries, QStringLiteral("fit"), QStringLiteral("off"), e.fitEnabled);

    if (!writeIniDocument(path, doc)) {
        emit noticeRequested(QStringLiteral("Failed to write model preset file: %1").arg(path));
        return;
    }
    emit presetSaved(path);
    emit noticeRequested(QStringLiteral("Saved preset for %1.").arg(section_name));
}

void ModelSettingsPage::applyTheme() {
    const auto& pal = theme_->palette();
    setStyleSheet(QStringLiteral(R"(
        QWidget { background-color: %1; color: %2; font-size: 13px; }
        QFrame[settingsCard="true"] {
            background-color: %3;
            border: 1px solid %4;
            border-radius: 12px;
        }
        QLabel[sectionTitle="true"] {
            font-size: 13px;
            font-weight: 600;
            color: %2;
        }
        QLineEdit, QComboBox, QSpinBox {
            background-color: %1;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 6px 10px;
        }
        QPushButton {
            background-color: %3;
            color: %2;
            border: 1px solid %4;
            border-radius: 8px;
            padding: 7px 14px;
            font-weight: 500;
        }
        QPushButton:hover { background-color: %5; }
    )").arg(pal.windowBg.name(), pal.textPrimary.name(), pal.elevatedBg.name(), pal.borderSubtle.name(), pal.hoverBg.name()));

    title_label_->setStyleSheet(QStringLiteral("font-size: 20px; font-weight: 600; color: %1;").arg(pal.textPrimary.name()));
    subtitle_label_->setStyleSheet(QStringLiteral("font-size: 12.5px; color: %1;").arg(pal.textSecondary.name()));
    preset_path_label_->setStyleSheet(QStringLiteral("font-size: 11px; color: %1;").arg(pal.textMuted.name()));
    fit_summary_label_->setStyleSheet(QStringLiteral("font-size: 12px; color: %1;").arg(pal.textSecondary.name()));
    save_btn_->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: none; border-radius: 8px; padding: 7px 16px; font-weight: 600; }"
        "QPushButton:hover { background-color: %3; }"
    ).arg(pal.accent.name(), pal.accentText.name(), pal.accentHover.name()));
}

} // namespace ciel::studio
