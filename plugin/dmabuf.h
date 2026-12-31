/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include <QHash>
#include <QList>
#include <QSGSimpleTextureNode>
#include <QSize>
#include <QStringList>

class QQuickWindow;
class QSGTexture;

/*
 * Zero-copy frames: the engine's GPU buffers (dma-buf) sampled directly by
 * the scene graph, instead of read back, copied through shared memory and
 * uploaded again. Needs Qt Quick on EGL/OpenGL and both processes on the
 * same GPU; everything else uses the shared-memory path.
 */
struct DmaBuf {
    struct Plane {
        int fd = -1;
        quint32 offset = 0;
        quint32 stride = 0;
    };
    QSize size;
    quint32 format = 0; // DRM fourcc
    quint64 modifier = 0;
    QList<Plane> planes;

    void close();
};

namespace DmaBufImport
{
// Engine arguments that offer it our render node and the layouts we can
// sample; empty when this process can't do it.
QStringList engineArguments();
}

// Shows one buffer at a time and keeps the textures of the few the engine
// cycles through. Lives and dies on the render thread, context current.
class DmaBufNode : public QSGSimpleTextureNode
{
public:
    explicit DmaBufNode(QQuickWindow *window);
    ~DmaBufNode() override;

    // False if the driver refuses the buffer.
    bool show(int id, const DmaBuf &buffer);
    // Drops the textures of buffers the engine no longer has.
    void keepOnly(const QHash<int, DmaBuf> &buffers);

private:
    struct Entry {
        unsigned int texture = 0;
        QSGTexture *wrapper = nullptr;
    };
    void destroy(const Entry &e);

    QQuickWindow *m_window;
    QHash<int, Entry> m_entries;
    int m_shown = -1;
};
