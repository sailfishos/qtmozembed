/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 *
 * Copyright (c) 2015 - 2019 Jolla Ltd.
 * Copyright (c) 2019 Open Mobile Platform LLC.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "qmozembedlog.h"
#include "qmozwindow_p.h"

#include "qmozwindow.h"
#include "runtime/qmozchromehost_p.h"
#include "runtime/qmozframestream_p.h"
#include "runtime/qmozsurface_p.h"

#include <QGuiApplication>
#include <QScreen>

#ifndef MOZWINDOW_ORIENTATION_CHANGE_TIMEOUT
// Coalesce updates posted in the same event-loop turn without delaying a
// settled Silica orientation change.
#define MOZWINDOW_ORIENTATION_CHANGE_TIMEOUT 0
#endif

namespace {

QMozSurfaceRotation qtToSurfaceRotation(int rotation)
{
    switch (rotation) {
    case 0:
    case 360:
        return QMozSurfaceRotation::Rotation0;
    case 90:
    case -270:
        return QMozSurfaceRotation::Rotation90;
    case 270:
    case -90:
        return QMozSurfaceRotation::Rotation270;
    case 180:
    case -180:
        return QMozSurfaceRotation::Rotation180;
    default:
        Q_UNREACHABLE();
        return QMozSurfaceRotation::Rotation0;
    }
}

} // namespace

QMozWindowPrivate::QMozWindowPrivate(QMozWindow &window, const QSize &size)
    : q(window)
    , mWindow(nullptr)
    , mCompositorCreated(false)
    , mReadyToPaint(true)
    , mSize(size)
    , mOrientation(Qt::PrimaryOrientation)
    , mPrimaryOrientation(qApp->primaryScreen()->primaryOrientation())
    , mPendingOrientation(Qt::PrimaryOrientation)
    , mOrientationFilterTimer(0)
    , mReserved(false)
{
}

QMozWindowPrivate::~QMozWindowPrivate()
{
    const QSharedPointer<QMozSurface> surface =
            QtMoz::takeWindowSurface(&q);
    Q_ASSERT(surface.isNull());
}

void QMozWindowPrivate::setSize(const QSize &size)
{
    if (size.isEmpty()) {
        qCDebug(lcEmbedLiteExt) << "Trying to set empty size: " << size;
    } else if (size != mSize) {
        mSize = size;
        const QSharedPointer<QMozSurface> surface =
                QtMoz::windowSurface(&q);
        if (surface) {
            surface->setSize(size);
        }
    }
}

void QMozWindowPrivate::setContentOrientation(Qt::ScreenOrientation orientation)
{
    if (mOrientationFilterTimer > 0) {
        q.killTimer(mOrientationFilterTimer);
        mOrientationFilterTimer = 0;
    }

    if (mPendingOrientation != orientation) {
        mPendingOrientation = orientation;
        q.pendingOrientationChanged(mPendingOrientation);
    }
    // Gecko queues widget creation when the window is reserved. Supply its
    // initial rotation before that task can lay out the chrome document.
    if (mWindow && !QtMoz::chromeInitialized(&q)) {
        applyOrientation();
    } else {
        mOrientationFilterTimer = q.startTimer(MOZWINDOW_ORIENTATION_CHANGE_TIMEOUT);
    }
}

void QMozWindowPrivate::setPrimaryOrientation(Qt::ScreenOrientation orientation)
{
    if (mPrimaryOrientation != orientation) {
        mPrimaryOrientation = orientation;
    }
}

void QMozWindowPrivate::timerEvent(QTimerEvent *event)
{
    if (event->timerId() == mOrientationFilterTimer) {
        q.killTimer(mOrientationFilterTimer);
        mOrientationFilterTimer = 0;
        applyOrientation();
        event->accept();
    }
}

void QMozWindowPrivate::applyOrientation()
{
    if (!mWindow) {
        return;
    }
    if (mOrientation == mPendingOrientation) {
        q.orientationChangeFiltered(mOrientation);
        return;
    }

    const int rotation = QGuiApplication::primaryScreen()->angleBetween(mPendingOrientation, mPrimaryOrientation);
    const QSharedPointer<QMozSurface> surface = QtMoz::windowSurface(&q);
    if (surface) {
        surface->setContentOrientation(qtToSurfaceRotation(rotation));
    }
    mOrientation = mPendingOrientation;
}

bool QMozWindowPrivate::setReadyToPaint(bool ready)
{
    QMutexLocker lock(&mReadyToPaintMutex);
    if (mReadyToPaint != ready) {
        mReadyToPaint = ready;
        return true;
    }
    return false;
}

void QMozWindowPrivate::WindowInitialized()
{
    QtMoz::markChromeInitialized(&q);
    q.initialized();
}

void QMozWindowPrivate::WindowDestroyed()
{
    QtMoz::clearChromeInitialized(&q);
    const QSharedPointer<QMozSurface> surface =
            QtMoz::takeWindowSurface(&q);
    if (surface) {
        surface->backendDestroyed();
    }
    const QSharedPointer<QtMoz::QMozFrameStream> frameStream =
            QtMoz::takeWindowFrameStream(&q);
    if (frameStream) {
        frameStream->backendDestroyed();
    }
    mWindow = nullptr;
    mReserved = false;
    q.released();
}

void QMozWindowPrivate::DrawOverlay(const nsIntRect &aRect)
{
    q.drawOverlay(QRect(aRect.x, aRect.y, aRect.width, aRect.height));
}

void QMozWindowPrivate::CompositorCreated()
{
    mCompositorCreated = true;
    q.compositorCreated();
}

void QMozWindowPrivate::CompositingFinished()
{
    q.drawOverlay(QRect(0, 0, mSize.width(), mSize.height()));
    q.compositingFinished();
}

bool QMozWindowPrivate::PreRender()
{
    QMutexLocker lock(&mReadyToPaintMutex);
    return mReadyToPaint;
}
