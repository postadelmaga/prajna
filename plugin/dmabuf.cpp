/*
 *  SPDX-FileCopyrightText: 2026 Francesco Magazzu
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "dmabuf.h"

#include <QGuiApplication>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QSGTexture>
#include <qpa/qplatformnativeinterface.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <unistd.h>

namespace
{
constexpr quint32 kArgb8888 = 0x34325241; // DRM_FORMAT_ARGB8888
constexpr quint64 kInvalidModifier = 0x00ffffffffffffffULL;

// newer than some eglext.h
#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

template<typename T>
T proc(const char *name)
{
    return reinterpret_cast<T>(eglGetProcAddress(name));
}

bool hasExtension(const char *list, const char *name)
{
    return list && QByteArray(list).split(' ').contains(name);
}
}

void DmaBuf::close()
{
    for (const Plane &p : std::as_const(planes))
        if (p.fd >= 0)
            ::close(p.fd);
    planes.clear();
}

QStringList DmaBufImport::engineArguments()
{
    if (qEnvironmentVariableIsSet("PRAJNA_NO_DMABUF"))
        return {};
    const auto api = QQuickWindow::graphicsApi();
    if (api != QSGRendererInterface::OpenGL && api != QSGRendererInterface::Unknown)
        return {};
    auto *native = QGuiApplication::platformNativeInterface();
    auto display = native ? static_cast<EGLDisplay>(native->nativeResourceForIntegration("egldisplay")) : EGL_NO_DISPLAY;
    if (display == EGL_NO_DISPLAY)
        return {};
    const char *ext = eglQueryString(display, EGL_EXTENSIONS);
    if (!hasExtension(ext, "EGL_EXT_image_dma_buf_import_modifiers"))
        return {};

    const auto queryDisplay = proc<PFNEGLQUERYDISPLAYATTRIBEXTPROC>("eglQueryDisplayAttribEXT");
    const auto queryDevice = proc<PFNEGLQUERYDEVICESTRINGEXTPROC>("eglQueryDeviceStringEXT");
    const auto queryModifiers = proc<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
    EGLAttrib device = 0;
    if (!queryDisplay || !queryDevice || !queryModifiers || !queryDisplay(display, EGL_DEVICE_EXT, &device) || !device)
        return {};
    const char *deviceExt = queryDevice(reinterpret_cast<EGLDeviceEXT>(device), EGL_EXTENSIONS);
    if (!hasExtension(deviceExt, "EGL_EXT_device_drm_render_node"))
        return {};
    const char *node = queryDevice(reinterpret_cast<EGLDeviceEXT>(device), EGL_DRM_RENDER_NODE_FILE_EXT);
    if (!node || !*node)
        return {}; // software rendering

    EGLint n = 0;
    if (!queryModifiers(display, kArgb8888, 0, nullptr, nullptr, &n) || n <= 0)
        return {};
    QList<EGLuint64KHR> modifiers(n);
    QList<EGLBoolean> externalOnly(n);
    if (!queryModifiers(display, kArgb8888, n, modifiers.data(), externalOnly.data(), &n))
        return {};
    QStringList list;
    for (int i = 0; i < n; ++i)
        if (!externalOnly[i] && modifiers[i] != kInvalidModifier)
            list << QString::number(modifiers[i], 16);
    if (list.isEmpty())
        return {};
    return {QStringLiteral("--dmabuf-device=%1").arg(QString::fromLocal8Bit(node)), QStringLiteral("--dmabuf-modifiers=%1").arg(list.join(QLatin1Char(',')))};
}

DmaBufNode::DmaBufNode(QQuickWindow *window)
    : m_window(window)
{
    setOwnsTexture(false);
    setFiltering(QSGTexture::Linear);
}

DmaBufNode::~DmaBufNode()
{
    for (const Entry &e : std::as_const(m_entries))
        destroy(e);
}

void DmaBufNode::destroy(const Entry &e)
{
    delete e.wrapper;
    if (auto *ctx = QOpenGLContext::currentContext())
        ctx->functions()->glDeleteTextures(1, &e.texture);
}

void DmaBufNode::keepOnly(const QHash<int, DmaBuf> &buffers)
{
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        // the one on screen stays until another replaces it
        if (buffers.contains(it.key()) || it.key() == m_shown) {
            ++it;
        } else {
            destroy(*it);
            it = m_entries.erase(it);
        }
    }
}

bool DmaBufNode::show(int id, const DmaBuf &b)
{
    auto it = m_entries.find(id);
    if (it == m_entries.end()) {
        auto *ctx = QOpenGLContext::currentContext();
        const EGLDisplay display = eglGetCurrentDisplay();
        const auto createImage = proc<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
        const auto destroyImage = proc<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR");
        using ImageTarget = void (*)(GLenum, void *);
        const auto imageTarget = proc<ImageTarget>("glEGLImageTargetTexture2DOES");
        if (!ctx || display == EGL_NO_DISPLAY || !createImage || !destroyImage || !imageTarget || b.planes.isEmpty() || b.planes.size() > 4)
            return false;
        QList<EGLint> attribs{EGL_WIDTH, b.size.width(), EGL_HEIGHT, b.size.height(), EGL_LINUX_DRM_FOURCC_EXT, EGLint(b.format)};
        static constexpr EGLint fd[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
        static constexpr EGLint offset[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT};
        static constexpr EGLint pitch[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT};
        static constexpr EGLint modLo[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
        static constexpr EGLint modHi[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
        for (int i = 0; i < b.planes.size(); ++i) {
            attribs << fd[i] << b.planes[i].fd << offset[i] << EGLint(b.planes[i].offset) << pitch[i] << EGLint(b.planes[i].stride);
            if (b.modifier != kInvalidModifier)
                attribs << modLo[i] << EGLint(b.modifier & 0xffffffff) << modHi[i] << EGLint(b.modifier >> 32);
        }
        attribs << EGL_NONE;
        const EGLImageKHR image = createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attribs.constData());
        if (image == EGL_NO_IMAGE_KHR)
            return false;
        Entry e;
        auto *gl = ctx->functions();
        gl->glGenTextures(1, &e.texture);
        gl->glBindTexture(GL_TEXTURE_2D, e.texture);
        while (gl->glGetError() != GL_NO_ERROR) { }
        imageTarget(GL_TEXTURE_2D, image);
        const bool ok = gl->glGetError() == GL_NO_ERROR;
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        destroyImage(display, image); // the texture keeps the buffer
        if (ok)
            e.wrapper = QNativeInterface::QSGOpenGLTexture::fromNative(e.texture, m_window, b.size, QQuickWindow::TextureHasAlphaChannel);
        if (!e.wrapper) {
            destroy(e);
            return false;
        }
        it = m_entries.insert(id, e);
    }
    m_shown = id;
    setTexture(it->wrapper);
    markDirty(DirtyMaterial);
    return true;
}
