/* -*- Mode: C++; tab-width: 4; indent-tabs-mode: nil; c-basic-offset: 4 -*-
 *
 * Copyright (c) 2013 - 2019 Jolla Ltd.
 * Copyright (c) 2019 Open Mobile Platform LLC.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this file,
 * You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "quickmozview.h"
#include "qmoznativeview.h"

#include "mozilla-config.h"
#include "qmozcontext.h"
#include "qmozembedlog.h"
#include "mozilla/embedlite/EmbedLiteApp.h"
#include "mozilla/TimeStamp.h"

#include <QGuiApplication>
#include <QPointer>
#include <QThread>
#include <QTimer>
#include <QMutexLocker>
#include <QtQuick/qquickwindow.h>
#include <QtGui/QOpenGLShaderProgram>
#include <QtGui/QOpenGLContext>
#include <QRunnable>
#include <QScreen>
#include <QSGSimpleRectNode>
#include <QSGSimpleTextureNode>
#include <QQmlInfo>

#include "qmozview_p.h"
#include "qmozextmaterialnode.h"
#include "qmozscrolldecorator.h"
#include "qmozexttexture.h"
#include "qmozwindow.h"
#include "qmozwindow_p.h"
#include "runtime/qmozchromesession_p.h"
#include "runtime/qmozchromehost_p.h"
#include "runtime/qmozchromewindowregistry_p.h"
#include "runtime/qmozframestream_p.h"
#include "runtime/qmoztexturelease_p.h"

using namespace mozilla;
using namespace mozilla::embedlite;

namespace {

const char ChromeViewDestroyingProperty[] =
        "_qmozChromeViewDestroying";

class ObjectCleanup : public QRunnable
{
public:
    ObjectCleanup(QObject *object)
        : m_object(object)
    {
    }

    void run()
    {
        delete m_object;
    }

private:
    QObject * const m_object;
};

QSizeF webContentWindowSize(Qt::ScreenOrientation orientation, const QSizeF &size)
{
    // Set size for EmbedLiteWindow in screen native orientation.
    QSizeF result = size;
    if ((qApp->primaryScreen()->primaryOrientation() == Qt::PortraitOrientation)
            == (orientation == Qt::LandscapeOrientation || orientation == Qt::InvertedLandscapeOrientation)) {
        result.transpose();
    }
    return result;
}

}

QuickMozView::QuickMozView(QQuickItem *parent)
    : QQuickItem(parent)
    , d(new QMozViewPrivate(new IMozQView<QuickMozView>(*this), this))
    , mTexture(nullptr)
    , mOrientation(qApp->primaryScreen()->primaryOrientation())
    , mExplicitViewportWidth(false)
    , mExplicitViewportHeight(false)
    , mExplicitOrientation(false)
    , mComposited(false)
    , mFollowItemGeometry(true)
    , mPlatformFrameGeneration(0)
{
    const quint64 textureConsumerId =
            QtMoz::registerTextureFrameConsumer(this);
    Q_ASSERT(textureConsumerId != 0);
    Q_UNUSED(textureConsumerId);
    setFlag(ItemHasContents, true);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::RightButton | Qt::MiddleButton);
    setFlag(ItemIsFocusScope, true);
    setFlag(ItemAcceptsDrops, true);
    setFlag(ItemAcceptsInputMethod, true);

    d->mContext = QMozContext::instance();
    connect(d->mContext, &QMozContext::initialized,
            this, &QuickMozView::scheduleViewCreation);
    connect(this, &QQuickItem::windowChanged, this,
            [this](QQuickWindow *quickWindow) {
        if (d->mQuickWindow) {
            disconnect(d->mQuickWindow.data(), &QWindow::widthChanged,
                       this, &QuickMozView::scheduleViewCreation);
            disconnect(d->mQuickWindow.data(), &QWindow::heightChanged,
                       this, &QuickMozView::scheduleViewCreation);
        }
        d->mQuickWindow = quickWindow;
        if (quickWindow) {
            connect(quickWindow, &QWindow::widthChanged,
                    this, &QuickMozView::scheduleViewCreation);
            connect(quickWindow, &QWindow::heightChanged,
                    this, &QuickMozView::scheduleViewCreation);
        }
        scheduleViewCreation();
    });
    connect(this, &QuickMozView::setIsActive, this, &QuickMozView::SetIsActive);
    connect(this, &QuickMozView::viewInitialized, this, &QuickMozView::processViewInitialization);
    connect(this, &QuickMozView::enabledChanged, this, &QuickMozView::updateEnabled);
    connect(this, &QuickMozView::loadProgressChanged, d, &QMozViewPrivate::updateLoaded);
    connect(this, &QuickMozView::loadingChanged, d, &QMozViewPrivate::updateLoaded);
    connect(this, &QuickMozView::scrollableOffsetChanged, this, &QuickMozView::updateMargins);
    connect(this, &QuickMozView::firstPaint, this, &QuickMozView::requestPresentationUpdate);
    updateEnabled();
}

QuickMozView::~QuickMozView()
{
    // QQuickItem detaches from its window after our private state is deleted.
    disconnect(this, &QQuickItem::windowChanged, this, nullptr);
    setProperty(ChromeViewDestroyingProperty, true);
    const quint64 textureConsumerId =
            QtMoz::textureFrameConsumerId(this);
    QtMoz::detachChromeSession(d);
    QMozWindow * const chromeWindow = d->mMozWindow
            && QtMoz::isChromeQuickOwned(d->mMozWindow.data())
            ? d->mMozWindow.data() : nullptr;
    if (d->mMozWindow && !chromeWindow) {
        QtMoz::clearWindowFrameConsumer(d->mMozWindow.data(), this);
        releaseResources();
    }

    if (chromeWindow) {
        QtMoz::drainTrackedChromeWindow(d->mContext, chromeWindow);
    }
    QtMoz::unregisterTextureFrameConsumer(this, textureConsumerId);
    delete d;
    d = nullptr;
}

void QuickMozView::SetIsActive(bool aIsActive)
{
    if (QThread::currentThread() == thread()) {
        QtMoz::chromeSessionSetActive(d, aIsActive);
    } else {
        Q_EMIT setIsActive(aIsActive);
    }
}

void QuickMozView::processViewInitialization()
{
    // This is connected to view initialization. View must be initialized
    // over here.
    Q_ASSERT(d->mViewInitialized);
    SetIsActive(d->mActive);
}

void QuickMozView::updateEnabled()
{
    d->mEnabled = QQuickItem::isEnabled();
}

void QuickMozView::itemChange(ItemChange change, const ItemChangeData &data)
{
    if (change == ItemSceneChange) {
        if (data.window) {
            connect(data.window, &QQuickWindow::contentOrientationChanged, this, &QuickMozView::updateOrientation);

            // Update the orientation, but without emitting an orientationChanged signal
            // Emitting the signal at this point will cause a SIGSEGV because
            // the QML item isn't ready to be activated just yet, see JB#57688
            blockSignals(true);
            updateOrientation(data.window->contentOrientation());
            blockSignals(false);
        }
    }
    QQuickItem::itemChange(change, data);
}

void QuickMozView::geometryChanged(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    updateContentSize(QSizeF(
                mExplicitViewportWidth ? d->mSize.width() : newGeometry.width(),
                mExplicitViewportHeight ? d->mSize.height() : newGeometry.height()));

    QQuickItem::geometryChanged(newGeometry, oldGeometry);
}

QSGNode * QuickMozView::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    if (QtMoz::takeTextureFrameInvalidation(
            QtMoz::textureFrameConsumerId(this))) {
        mTexture = nullptr;
        delete oldNode;
        oldNode = nullptr;
    }

    // If the dimensions are entirely invalid return no node.
    if (width() <= 0 || height() <= 0) {
        delete oldNode;

        delete mTexture;
        mTexture = nullptr;

        return nullptr;
    }

    // A reset clears the producer image and painted state while the previous
    // composite flag may still be set. Do not retain that imported texture.
    const bool invalidTexture = !QtMoz::windowFrameIsValid(
            mComposited, d->mHasCompositor,
            d->mMozWindow && d->mMozWindow->isReserved()
                && QtMoz::chromeInitialized(d->mMozWindow.data()),
            d->mMozWindow);

    if (mTexture && invalidTexture) {
        delete oldNode;
        oldNode = nullptr;

        delete mTexture;
        mTexture = nullptr;
    }

    QRectF boundingRect(d->renderingOffset(), d->mSize);

    if (!mTexture && invalidTexture) {
        QSGSimpleRectNode *node = static_cast<QSGSimpleRectNode *>(oldNode);
        if (!node) {
            node = new QSGSimpleRectNode;
        }
        node->setColor(d->mBackgroundColor);
        node->setRect(boundingRect);

        return node;
    }

    if (!mTexture) {
        delete oldNode;
        oldNode = nullptr;
    }

    MozMaterialNode *node = static_cast<MozMaterialNode *>(oldNode);

    if (!node) {
#if defined(QT_OPENGL_ES_2)
        QMozExtTexture * const texture = new QMozExtTexture;
        mTexture = texture;

        connect(texture, &QMozExtTexture::platformFrameAcquired,
                this, &QuickMozView::platformFrameAcquired,
                Qt::QueuedConnection);

        const bool attached = QtMoz::attachTextureFrameLease(
                texture, d->mMozWindow.data(), this,
                QtMoz::textureFrameConsumerId(this), window());
        if (!attached) {
            qCCritical(lcEmbedLiteExt)
                    << "Failed to attach chrome platform-frame texture";
            delete texture;
            mTexture = nullptr;
            return nullptr;
        }

        connect(texture, &QMozExtTexture::withPlatformImage,
                d->mMozWindow, &QMozWindow::withPlatformImage,
                Qt::DirectConnection);

        node = new MozMaterialNode;
#else
#warning "Implement me for non ES2 platform"
//        node = new MozMaterialNode;
        return nullptr;
#endif

        node->setTexture(mTexture);
    }

    QMozExtTexture * const texture =
            static_cast<QMozExtTexture *>(mTexture);
    texture->requirePlatformFrame(
                d->mSize.toSize(), mPlatformFrameRequirement);
    node->setRect(boundingRect);
    node->setOrientation(mOrientation);
    node->setSurfaceOrientation(window() ? window()->contentOrientation() : Qt::PrimaryOrientation);
    node->markDirty(QSGNode::DirtyMaterial);

    return node;
}

void QuickMozView::releaseResources()
{
    const quint64 consumerId = QtMoz::textureFrameConsumerId(this);
    if (QtMoz::hasTextureFrameLease(consumerId)) {
        QtMoz::scheduleTextureFrameCleanupForConsumer(consumerId);
        mTexture = nullptr;
        return;
    }
    if (QtMoz::takeTextureFrameInvalidation(consumerId)) {
        mTexture = nullptr;
        return;
    }

#if defined(QT_OPENGL_ES_2)
    if (QMozExtTexture * const texture = d->mMozWindow ? qobject_cast<QMozExtTexture *>(mTexture) : nullptr) {
        disconnect(texture, &QMozExtTexture::withPlatformImage,
                   d->mMozWindow, &QMozWindow::withPlatformImage);
    }
#endif

    if (QMozExtTexture * const texture =
            qobject_cast<QMozExtTexture *>(mTexture)) {
        if (QtMoz::scheduleTextureFrameCleanup(texture)) {
            mTexture = nullptr;
            return;
        }
    }

    if (QQuickWindow * const window = mTexture
            ? QQuickItem::window() : nullptr) {
        // The texture may still be sampled by the frame being rendered.
        // Delete it only after that draw, with the QSG GL context current, so
        // its consumer fence truthfully covers every use of the EGLImage.
        window->scheduleRenderJob(new ObjectCleanup(mTexture),
                                  QQuickWindow::AfterRenderingStage);
        mTexture = nullptr;
    }
}

int QuickMozView::parentId() const
{
    return d->mParentID;
}

bool QuickMozView::privateMode() const
{
    return d->mPrivateMode;
}

bool QuickMozView::active() const
{
    return d->mActive;
}

void QuickMozView::setActive(bool active)
{
    if (d->mActive != active) {
        d->mActive = active;
        if (d->mMozWindow) {
            if (active) {
                QtMoz::setWindowFrameConsumer(
                        d->mMozWindow.data(), this, [this]() {
                    requestPresentationUpdate();
                });
                resumeRendering();
                polish();
            } else {
                QtMoz::clearWindowFrameConsumer(
                        d->mMozWindow.data(), this);
            }
        }
        SetIsActive(active);
        if (!active) {
            mComposited = false;
            requestPresentationUpdate();
        }
        Q_EMIT activeChanged();
    }
}

bool QuickMozView::loaded() const
{
    return d->mLoaded;
}

QAbstractItemModel *QuickMozView::tabModel() const
{
    return d->tabModel();
}

QString QuickMozView::selectedTabId() const
{
    return d->selectedTabId();
}

int QuickMozView::selectedTabIndex() const
{
    return d->selectedTabIndex();
}

bool QuickMozView::restoreTabs(const QVariantList &tabs,
                               int selectedTabIndex)
{
    return d->restoreTabs(tabs, selectedTabIndex);
}

bool QuickMozView::newTab(const QString &url,
                          const QString &persistentId,
                          bool fromExternal, bool inBackground)
{
    return d->newTab(url, persistentId, fromExternal, inBackground);
}

bool QuickMozView::associateTab(const QString &tabId,
                                const QString &persistentId)
{
    return d->associateTab(tabId, persistentId);
}

bool QuickMozView::selectTab(const QString &tabId)
{
    return d->selectTab(tabId);
}

bool QuickMozView::closeTab(const QString &tabId)
{
    return d->closeTab(tabId);
}

/*!
 * \fn QuickMozView::updateContentSize(const QSize &size)
 * Updates web content size to given \a size. Web content size can be
 * also smaller or greater than QuickMozView size.
 *
 * NB: We are omitting square size as that introduces glitches when
 * rotating item. Downside is that by doing this we break intentional
 * resizing to square.
 */
void QuickMozView::updateContentSize(const QSizeF &size)
{
    const QSizeF originalSize = d->mSize;

    polish();

    d->setSize(size);
    scheduleViewCreation();

    if (d->mSize != originalSize) {
        requirePlatformFrame();
    }

    if (d->mSize.width() != originalSize.width()) {
        Q_EMIT viewportWidthChanged();
    }
    if (d->mSize.height() != originalSize.height()) {
        Q_EMIT viewportHeightChanged();
    }
}

void QuickMozView::compositingFinished()
{
    if (d->mActive) {
        mComposited = true;
        requestPresentationUpdate();
    }
}

void QuickMozView::prepareMozWindow()
{
    if (d->mSize.isEmpty()) {
        QQuickWindow *quickWindow = window();
        if (!quickWindow || quickWindow->size().isEmpty()) {
            return;
        }
        d->mSize = quickWindow->size();
    }

    // Preserve the traditional single-view behaviour unless the embedder has
    // explicitly requested a zero-tab chrome window.
    const QByteArray chromeInitialUrl = QtMoz::chromeInitialUrl(
            this, QByteArrayLiteral("about:blank"));
    QMozWindow *mozWindow = nullptr;
    if (d->mMozWindow) {
        mozWindow = d->mMozWindow.data();
    } else {
        mozWindow = new QMozWindow(
                webContentWindowSize(mOrientation, d->mSize).toSize());
        QtMoz::setChromeInitialUrl(mozWindow, chromeInitialUrl);
        QtMoz::setChromePrivate(mozWindow, d->mPrivateMode);
        QtMoz::setChromeQuickOwned(mozWindow);
        mozWindow->reserve();
        if (!mozWindow->isReserved()) {
            delete mozWindow;
            return;
        }
        const QPointer<QuickMozView> guardedView(this);
        const QPointer<QMozWindow> guardedWindow(mozWindow);
        const void * const consumer = this;
        const quint64 textureConsumerId =
                QtMoz::textureFrameConsumerId(this);
        if (!QtMoz::trackChromeWindow(
                d->mContext, mozWindow,
                [guardedView, guardedWindow, consumer,
                 textureConsumerId](
                        const QtMoz::QMozChromeWindowDrainComplete &done) {
                if (!guardedWindow) {
                    done();
                    return;
                }

                QMozWindow * const window = guardedWindow.data();
                QtMoz::clearWindowFrameConsumer(window, consumer);
                QtMoz::clearWindowPendingFrame(window);
                if (!guardedView
                        || guardedView->property(
                            ChromeViewDestroyingProperty).toBool()) {
                    if (!QtMoz::drainTextureFramesForConsumer(
                            textureConsumerId, done)) {
                        QtMoz::scheduleTextureCleanupComplete(done);
                    }
                    return;
                }

                QuickMozView * const view = guardedView.data();
                if (!view->releasePresentation()) {
                    return;
                }
                if (view->d->mViewInitialized
                        || QtMoz::chromeSessionUniqueId(view->d) != 0) {
                    view->d->ViewDestroyed();
                    if (!guardedView) {
                        if (!QtMoz::drainTextureFramesForConsumer(
                                textureConsumerId, done)) {
                            QtMoz::scheduleTextureCleanupComplete(done);
                        }
                        return;
                    }
                }
                view->mComposited = false;
                view->d->mHasCompositor = false;
                view->requestPresentationUpdate();

                if (QtMoz::drainTextureFramesForConsumer(
                        textureConsumerId, done)) {
                    return;
                }
                QtMoz::scheduleTextureCleanupComplete(done);
        })) {
            connect(mozWindow, &QMozWindow::released,
                    mozWindow, &QObject::deleteLater);
            mozWindow->release();
            return;
        }
    }

    if (d->mDirtyState & QMozViewPrivate::DirtySize && d->mActive) {
        mozWindow->setSize(webContentWindowSize(mOrientation, d->mSize).toSize());
    }

    // Inactive sessions also publish screen bounds when their widget is created.
    mozWindow->setContentOrientation(mOrientation);

    d->setMozWindow(mozWindow);
    d->attachChromeSession();
    const QPointer<QuickMozView> guardedView(this);
    const QPointer<QMozWindow> guardedWindow(mozWindow);
    const quint64 releaseConsumerId =
            QtMoz::textureFrameConsumerId(this);
    connect(mozWindow, &QMozWindow::released, this,
            [guardedView, guardedWindow, releaseConsumerId]() {
            QtMoz::finishTextureFrameConsumerDrain(releaseConsumerId);
            if (!guardedView) {
                return;
            }
            QuickMozView * const view = guardedView.data();
            if (view->d->mMozWindow.data() == guardedWindow.data()) {
                QtMoz::clearWindowFrameConsumer(
                        guardedWindow.data(), view);
                QtMoz::detachChromeSession(view->d);
                view->d->clearChromeTabs();
                view->mComposited = false;
                view->d->mHasCompositor = false;
                view->d->mViewInitialized = false;
                view->d->mMozWindow = nullptr;
                view->requestPresentationUpdate();
            }
    }, Qt::UniqueConnection);
    connect(mozWindow, &QMozWindow::compositingFinished,
            this, &QuickMozView::compositingFinished,
            Qt::UniqueConnection);
    if (d->mActive) {
        QtMoz::setWindowFrameConsumer(
                mozWindow, this, [this]() {
            requestPresentationUpdate();
        });
    }
}

void QuickMozView::applyMozWindowGeometry()
{
    if (!d->mMozWindow || d->mSize.isEmpty()) {
        return;
    }

    d->mMozWindow->setSize(
            webContentWindowSize(mOrientation, d->mSize).toSize());
    d->mMozWindow->setContentOrientation(mOrientation);
    d->mDirtyState &= ~QMozViewPrivate::DirtySize;
}

void QuickMozView::updateMargins()
{
    if (d->mViewInitialized) {
        QPointF offset = scrollableOffset();
        QMargins m = margins();
        if (offset.y() > m.top()) {
            m.setTop(0);
        } else {
            m.setTop(d->mTopMargin);
        }

        // The bottom margin reserves space for the input method or fixed
        // chrome. Scrolling must not change the embedder's requested inset.
        d->setMargins(m, false);
    }
}

void QuickMozView::mouseMoveEvent(QMouseEvent *e)
{
    const bool accepted = e->isAccepted();
    d->recvMouseEvent(e, QMozChromeMouseType::Move);
    e->setAccepted(accepted);
}

void QuickMozView::mousePressEvent(QMouseEvent *e)
{
    const bool accepted = e->isAccepted();
    d->recvMouseEvent(e, QMozChromeMouseType::Down);
    e->setAccepted(accepted);
}

void QuickMozView::mouseReleaseEvent(QMouseEvent *e)
{
    const bool accepted = e->isAccepted();
    d->recvMouseEvent(e, QMozChromeMouseType::Up);
    e->setAccepted(accepted);
}

void QuickMozView::setInputMethodHints(Qt::InputMethodHints hints)
{
    d->mInputMethodHints = hints;
}

void QuickMozView::inputMethodEvent(QInputMethodEvent *event)
{
    d->inputMethodEvent(event);
}

void QuickMozView::keyPressEvent(QKeyEvent *event)
{
    d->keyPressEvent(event);
}

void QuickMozView::keyReleaseEvent(QKeyEvent *event)
{
    d->keyReleaseEvent(event);
}

QVariant QuickMozView::inputMethodQuery(Qt::InputMethodQuery property) const
{
    return d->inputMethodQuery(property);
}

void QuickMozView::focusInEvent(QFocusEvent *event)
{
    d->setIsFocused(true);
    QQuickItem::focusInEvent(event);
}

void QuickMozView::focusOutEvent(QFocusEvent *event)
{
    d->setIsFocused(false);
    QQuickItem::focusOutEvent(event);
}

void QuickMozView::forceViewActiveFocus()
{
    forceActiveFocus();
    if (d->mViewInitialized) {
        setActive(true);
        d->setIsFocused(true);
    }
}

QUrl QuickMozView::url() const
{
    return d->url();
}

void QuickMozView::setUrl(const QUrl &url)
{
    load(url.toString(), false);
}

bool QuickMozView::isUrlResolved() const
{
    return d->isUrlResolved();
}

QString QuickMozView::title() const
{
    return d->mTitle;
}

int QuickMozView::loadProgress() const
{
    return d->mProgress;
}

bool QuickMozView::canGoBack() const
{
    return d->mCanGoBack;
}

bool QuickMozView::canGoForward() const
{
    return d->mCanGoForward;
}

bool QuickMozView::loading() const
{
    return d->mIsLoading;
}

QRectF QuickMozView::contentRect() const
{
    return d->mContentRect;
}

QSizeF QuickMozView::scrollableSize() const
{
    return d->mScrollableSize;
}

QPointF QuickMozView::scrollableOffset() const
{
    return d->mScrollableOffset;
}

bool QuickMozView::atXBeginning() const
{
    return d->mAtXBeginning;
}

bool QuickMozView::atXEnd() const
{
    return d->mAtXEnd;
}

bool QuickMozView::atYBeginning() const
{
    return d->mAtYBeginning;
}

bool QuickMozView::atYEnd() const
{
    return d->mAtYEnd;
}

float QuickMozView::resolution() const
{
    return d->mContentResolution;
}

bool QuickMozView::isPainted() const
{
    return d->mIsPainted;
}

QColor QuickMozView::backgroundColor() const
{
    return d->mBackgroundColor;
}

bool QuickMozView::dragging() const
{
    return d->mDragging;
}

bool QuickMozView::moving() const
{
    return d->mMoving;
}

bool QuickMozView::pinching() const
{
    return d->mPinching;
}

QMozScrollDecorator *QuickMozView::verticalScrollDecorator() const
{
    return &d->mVerticalScrollDecorator;
}

QMozScrollDecorator *QuickMozView::horizontalScrollDecorator() const
{
    return &d->mHorizontalScrollDecorator;
}

bool QuickMozView::chromeGestureEnabled() const
{
    return d->mChromeGestureEnabled;
}

void QuickMozView::setChromeGestureEnabled(bool value)
{
    d->setChromeGestureEnabled(value);
}

qreal QuickMozView::chromeGestureThreshold() const
{
    return d->mChromeGestureThreshold;
}

void QuickMozView::setChromeGestureThreshold(qreal value)
{
    d->setChromeGestureThreshold(value);
}

int QuickMozView::dynamicToolbarHeight() const
{
    return d->mDynamicToolbarHeight;
}

void QuickMozView::setDynamicToolbarHeight(int height)
{
    d->setDynamicToolbarHeight(height);
}

bool QuickMozView::chrome() const
{
    return d->mChrome;
}

void QuickMozView::setChrome(bool value)
{
    d->setChrome(value);
}

qreal QuickMozView::contentWidth() const
{
    return d->mScrollableSize.width();
}

qreal QuickMozView::contentHeight() const
{
    return d->mScrollableSize.height();
}

QMargins QuickMozView::margins() const
{
    return d->mMargins;
}

int QuickMozView::marginTop() const
{
    return d->mMargins.top();
}

void QuickMozView::setMarginTop(int margin)
{
    QMargins margins = d->mMargins;
    margins.setTop(margin);
    d->setMargins(margins, true);
}

int QuickMozView::marginRight() const
{
    return d->mMargins.right();
}

void QuickMozView::setMarginRight(int margin)
{
    QMargins margins = d->mMargins;
    margins.setRight(margin);
    d->setMargins(margins, true);
}

int QuickMozView::marginBottom() const
{
    return d->mMargins.bottom();
}

void QuickMozView::setMarginBottom(int margin)
{
    QMargins margins = d->mMargins;
    margins.setBottom(margin);
    d->setMargins(margins, true);
}

int QuickMozView::marginLeft() const
{
    return d->mMargins.left();
}

void QuickMozView::setMarginLeft(int margin)
{
    QMargins margins = d->mMargins;
    margins.setLeft(margin);
    d->setMargins(margins, true);
}

QMargins QuickMozView::safeAreaInsets() const
{
    return d->mSafeAreaInsets;
}

void QuickMozView::setSafeAreaInsets(QMargins insets)
{
    d->setSafeAreaInsets(insets);
}

int QuickMozView::safeAreaInsetTop() const
{
    return d->mSafeAreaInsets.top();
}

void QuickMozView::setSafeAreaInsetTop(int inset)
{
    QMargins insets = d->mSafeAreaInsets;
    insets.setTop(inset);
    d->setSafeAreaInsets(insets);
}

int QuickMozView::safeAreaInsetRight() const
{
    return d->mSafeAreaInsets.right();
}

void QuickMozView::setSafeAreaInsetRight(int inset)
{
    QMargins insets = d->mSafeAreaInsets;
    insets.setRight(inset);
    d->setSafeAreaInsets(insets);
}

int QuickMozView::safeAreaInsetBottom() const
{
    return d->mSafeAreaInsets.bottom();
}

void QuickMozView::setSafeAreaInsetBottom(int inset)
{
    QMargins insets = d->mSafeAreaInsets;
    insets.setBottom(inset);
    d->setSafeAreaInsets(insets);
}

int QuickMozView::safeAreaInsetLeft() const
{
    return d->mSafeAreaInsets.left();
}

void QuickMozView::setSafeAreaInsetLeft(int inset)
{
    QMargins insets = d->mSafeAreaInsets;
    insets.setLeft(inset);
    d->setSafeAreaInsets(insets);
}

Qt::ScreenOrientation QuickMozView::orientation() const
{
    return mOrientation;
}

void QuickMozView::setOrientation(Qt::ScreenOrientation orientation)
{
    mExplicitOrientation = true;
    if (mOrientation != orientation && orientation != Qt::PrimaryOrientation) {
        polish();

        mOrientation = orientation;
        requirePlatformFrame();

        Q_EMIT orientationChanged();
    }
}

void QuickMozView::resetOrientation()
{
    mExplicitOrientation = false;
    if (QQuickWindow *window = this->window()) {
        updateOrientation(window->contentOrientation());
    }
}

void QuickMozView::updateOrientation(Qt::ScreenOrientation orientation)
{
    if (!mExplicitOrientation) {
        polish();

        if (mOrientation != orientation) {
            mOrientation = orientation;
            requirePlatformFrame();

            Q_EMIT orientationChanged();
        }
    }
}

qreal QuickMozView::viewportWidth() const
{
    return d->mSize.width();
}

void QuickMozView::setViewportWidth(qreal width)
{
    mExplicitViewportWidth = true;
    updateContentSize(QSize(width, d->mSize.height()));
}

void QuickMozView::resetViewportWidth()
{
    mExplicitViewportWidth = false;
    updateContentSize(QSize(width(), d->mSize.height()));
}

qreal QuickMozView::viewportHeight() const
{
    return d->mSize.height();
}

void QuickMozView::setViewportHeight(qreal height)
{
    mExplicitViewportHeight = true;
    updateContentSize(QSize(d->mSize.width(), height));
}

void QuickMozView::resetViewportHeight()
{
    mExplicitViewportHeight = false;
    updateContentSize(QSize(d->mSize.width(), height()));
}

void QuickMozView::setMargins(QMargins margins)
{
    d->setMargins(margins, true);
}

void QuickMozView::loadHtml(const QString &html, const QUrl &baseUrl)
{
    Q_UNUSED(baseUrl)

    loadText(html, QStringLiteral("text/html"));
}

void QuickMozView::loadText(const QString &text, const QString &mimeType)
{
    d->load((QLatin1String("data:") + mimeType + QLatin1String(";charset=utf-8,")
             + QString::fromUtf8(QUrl::toPercentEncoding(text))), false);
}

void QuickMozView::goBack()
{
    d->goBack();
}

void QuickMozView::goForward()
{
    d->goForward();
}

void QuickMozView::stop()
{
    d->stop();
}

void QuickMozView::cancelPendingNavigation()
{
    d->cancelPendingNavigation();
}

void QuickMozView::reload()
{
    d->reload();
}

void QuickMozView::load(const QString &url, bool fromExternal)
{
    d->load(url, fromExternal);
}

void QuickMozView::scrollTo(int x, int y)
{
    d->scrollTo(x, y);
}

void QuickMozView::scrollBy(int x, int y)
{
    d->scrollBy(x, y);
}

void QuickMozView::runJavaScript(const QString &script,
                                 const QJSValue &callback,
                                 const QJSValue &errorCallback)
{
    d->runJavaScript(script, callback, errorCallback);
}

// This should be a const method returning a pointer to a const object
// but unfortunately this conflicts with it being exposed as a Q_PROPERTY
QMozSecurity *QuickMozView::security()
{
    return &d->mSecurity;
}

bool QuickMozView::backgroundMediaEnabled() const
{
    return d->mBackgroundMediaEnabled;
}
void QuickMozView::setBackgroundMediaEnabled(bool enabled)
{
    if (d->mBackgroundMediaEnabled == enabled) return;
    d->mBackgroundMediaEnabled = enabled;
    QtMoz::chromeSessionSetBackgroundMediaEnabled(d, enabled);
    Q_EMIT backgroundMediaEnabledChanged();
}

bool QuickMozView::throttlePainting() const
{
    return d->mThrottlePainting;
}

int QuickMozView::platformFrameGeneration() const
{
    return mPlatformFrameGeneration;
}

void QuickMozView::platformFrameAcquired()
{
    ++mPlatformFrameGeneration;
    Q_EMIT platformFrameGenerationChanged();
    requestPresentationUpdate();
}

void QuickMozView::requirePlatformFrame()
{
    if (++mPlatformFrameRequirement == 0) {
        ++mPlatformFrameRequirement;
    }
    requestPresentationUpdate();
}

void QuickMozView::setThrottlePainting(bool throttle)
{
    if (d->mThrottlePainting != throttle) {
        d->setThrottlePainting(throttle);
        Q_EMIT throttlePaintingChanged();
    }
}

bool QuickMozView::fullscreen() const
{
    return d->fullscreen();
}

void QuickMozView::sendAsyncMessage(const QString &name, const QVariant &variant)
{
    d->sendAsyncMessage(name, variant);
}

bool QuickMozView::sendAsyncMessageToTab(
        const QString &tabId, const QString &name,
        const QVariant &variant)
{
    return d->sendAsyncMessageToTab(tabId, name, variant);
}

void QuickMozView::addMessageListener(const QString &name)
{
    d->addMessageListener(name.toStdString());
}

void QuickMozView::addMessageListeners(const std::vector<std::string> &messageNamesList)
{
    d->addMessageListeners(messageNamesList);
}

void QuickMozView::loadFrameScript(const QString &name)
{
    d->loadFrameScript(name);
}

void QuickMozView::newWindow(const QString &url)
{
#ifdef DEVELOPMENT_BUILD
    qCDebug(lcEmbedLiteExt) << "New Window:" << url.toUtf8().data();
#endif
}

quint32 QuickMozView::uniqueId() const
{
    return QtMoz::chromeSessionUniqueId(d);
}

void QuickMozView::setParentId(unsigned parentId)
{
    d->setParentId(parentId);
}

void QuickMozView::setParentBrowsingContext(uintptr_t parentBrowsingContext)
{
    d->setParentBrowsingContext(parentBrowsingContext);
}

void QuickMozView::setPrivateMode(bool aPrivateMode)
{
    if (isComponentComplete()) {
        // View is created directly in componentComplete() if mozcontext ready
        qmlInfo(this) << "privateMode cannot be changed after view is created";
        return;
    }

    if (aPrivateMode != d->mPrivateMode) {
        d->mPrivateMode = aPrivateMode;
        Q_EMIT privateModeChanged();
    }
}

bool QuickMozView::hidden() const
{
    return d->mHidden;
}

void QuickMozView::setHidden(bool aHidden)
{
    if (isComponentComplete()) {
        // View is created directly in componentComplete() if mozcontext ready
        qmlInfo(this) << "hidden state cannot be changed after view is created";
        return;
    }

    if (aHidden != d->mHidden) {
        d->mHidden = aHidden;
        Q_EMIT hiddenChanged();
    }
}

bool QuickMozView::desktopMode() const
{
    return d->mDesktopMode;
}

void QuickMozView::setDesktopMode(bool desktopMode)
{
    d->setDesktopMode(desktopMode);
}

bool QuickMozView::javascriptEnabled() const
{
    return d->mJavascriptEnabled;
}

void QuickMozView::setJavascriptEnabled(bool enabled)
{
    d->setJavascriptEnabled(enabled);
}

void QuickMozView::synthTouchBegin(const QVariant &touches)
{
    d->synthTouchBegin(touches);
}

void QuickMozView::synthTouchMove(const QVariant &touches)
{
    d->synthTouchMove(touches);
}

void QuickMozView::synthTouchEnd(const QVariant &touches)
{
    d->synthTouchEnd(touches);
}

void QuickMozView::suspendView()
{
    if (d->mMozWindow) {
        setActive(false);
        const quint64 tabId = d->selectedChromeTabId();
        if (tabId) {
            QtMoz::chromeSessionSuspendTimeouts(d, tabId);
        }
        d->mMozWindow->suspendRendering();
    }
}

void QuickMozView::resumeView()
{
    if (d->mMozWindow) {
        const bool wasActive = d->mActive;
        setActive(true);
        const quint64 tabId = d->selectedChromeTabId();
        if (tabId) {
            QtMoz::chromeSessionResumeTimeouts(d, tabId);
        }
        if (wasActive) {
            d->mMozWindow->resumeRendering();
        }
    }
}

void QuickMozView::touchEvent(QTouchEvent *event)
{
    if (event && event->type() == QEvent::TouchBegin) {
        Q_EMIT touched();
    }
    d->touchEvent(event);
}

void QuickMozView::timerEvent(QTimerEvent *event)
{
    d->timerEvent(event);
    if (!event->isAccepted()) {
        QQuickItem::timerEvent(event);
    }
}

void QuickMozView::componentComplete()
{
    QQuickItem::componentComplete();
    scheduleViewCreation();
}

void QuickMozView::scheduleViewCreation()
{
    if (!isComponentComplete() || d->mMozWindow || d->mViewCreationPending) {
        return;
    }

    // Component completion can precede window attachment and anchor layout.
    // Retry after readiness changes without creating a window inside layout.
    d->mViewCreationPending = true;
    QTimer::singleShot(0, this, [this]() {
        d->mViewCreationPending = false;
        if (!d->mMozWindow && d->mContext->isInitialized()) {
            d->createView();
        }
    });
}

void QuickMozView::resumeRendering()
{
    d->mMozWindow->resumeRendering();
}

void QuickMozView::updatePolish()
{
    if (d->mMozWindow && d->mActive) {
        applyMozWindowGeometry();
    }
}

QString QuickMozView::httpUserAgent() const
{
    return d->httpUserAgent();
}

void QuickMozView::setHttpUserAgent(const QString &httpUserAgent)
{
    d->setHttpUserAgent(httpUserAgent);
}

bool QuickMozView::domContentLoaded() const
{
    return d->domContentLoaded();
}

void QuickMozView::requestPresentationUpdate()
{
    if (QMozNativeView *native = qobject_cast<QMozNativeView *>(this)) {
        native->requestPresentationUpdate();
        return;
    }
    update();
}

bool QuickMozView::releasePresentation()
{
    if (QMozNativeView *native = qobject_cast<QMozNativeView *>(this)) {
        return native->releasePresentation();
    }
    return true;
}
