#pragma once

#include <QObject>
#include <QTest>

class TestWinUtils : public QObject
{
    Q_OBJECT

private slots:
    void testTcpConnectionOwnerPidEstablished();
    void testTcpConnectionOwnerPidNoMatch();
    void testTcpConnectionOwnerPidNotEstablished();
};
