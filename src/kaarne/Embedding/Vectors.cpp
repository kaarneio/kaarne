// SPDX-License-Identifier: AGPL-3.0-or-later
#include "kaarne/Embedding/Vectors.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace kaarne::Embedding
{
    std::string vector_to_blob(std::span<const float> vec)
    {
        std::string blob;
        blob.resize(vec.size() * sizeof(float));
        if (!vec.empty())
        {
            std::memcpy(blob.data(), vec.data(), blob.size());
        }
        return blob;
    }

    std::vector<float> blob_to_vector(std::string_view blob)
    {
        std::vector<float> vec(blob.size() / sizeof(float));
        if (!vec.empty())
        {
            std::memcpy(vec.data(), blob.data(), vec.size() * sizeof(float));
        }
        return vec;
    }

    void normalize(std::vector<float>& vec)
    {
        double sum_sq = 0.0;
        for (const float v : vec)
        {
            sum_sq += static_cast<double>(v) * static_cast<double>(v);
        }
        const double norm = std::sqrt(sum_sq);
        if (norm == 0.0)
        {
            return;
        }
        for (float& v : vec)
        {
            v = static_cast<float>(static_cast<double>(v) / norm);
        }
    }

    float cosine(std::span<const float> a, std::span<const float> b)
    {
        if (a.empty() || b.empty() || a.size() != b.size())
        {
            return 0.0F;
        }

        double dot = 0.0;
        double norm_a = 0.0;
        double norm_b = 0.0;
        for (std::size_t i = 0; i < a.size(); ++i)
        {
            dot += static_cast<double>(a[i]) * static_cast<double>(b[i]);
            norm_a += static_cast<double>(a[i]) * static_cast<double>(a[i]);
            norm_b += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        }
        if (norm_a == 0.0 || norm_b == 0.0)
        {
            return 0.0F;
        }
        return static_cast<float>(dot / (std::sqrt(norm_a) * std::sqrt(norm_b)));
    }

    std::vector<TopKHit> top_k(
        std::span<const float> query,
        const std::vector<std::pair<std::string, std::vector<float>>>& corpus,
        std::size_t k)
    {
        std::vector<TopKHit> hits;
        hits.reserve(corpus.size());
        for (const auto& [owner_id, vec] : corpus)
        {
            hits.push_back(TopKHit{.owner_id = owner_id, .score = cosine(query, vec)});
        }

        // stable_sort so equal-score ties keep corpus order, matching the
        // documented behavior rather than leaving it to std::sort's
        // unspecified tie order.
        std::stable_sort(hits.begin(), hits.end(), [](const TopKHit& x, const TopKHit& y) { return x.score > y.score; });
        if (hits.size() > k)
        {
            hits.resize(k);
        }
        return hits;
    }
} // namespace kaarne::Embedding
