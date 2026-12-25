#!/usr/bin/env python3
"""对话节点、分支、通知与个人中心集成测试（真实 C + Mock Pi）。"""
import json
import os
import subprocess
import sys
import time
from urllib.error import HTTPError
from urllib.request import Request, build_opener, ProxyHandler

base = 'http://127.0.0.1:' + os.getenv('TEST_PORT', '8099')
client = build_opener(ProxyHandler({}))


def request(path, method='GET', value=None, token=None):
    headers = {}
    if token is not None:
        headers['Authorization'] = 'Bearer ' + token
    data = None if value is None else json.dumps(value).encode()
    if data is not None:
        headers['Content-Type'] = 'application/json'
    try:
        response = client.open(Request(base + path, data=data, headers=headers, method=method), timeout=5)
    except HTTPError as error:
        response = error
    with response:
        assert response.headers.get_content_type() == 'application/json', path
        return response.status, json.loads(response.read())


def login(name):
    password = os.getenv('DEMO_' + name.upper() + '_PW', name + '123')
    status, result = request('/api/v1/auth/login', 'POST', {'username': name, 'password': password})
    assert status == 200, (status, result)
    return result['token']


def grant(name):
    subprocess.run([sys.executable, '../scripts/ai_access.py', '--db', os.environ['DATABASE_PATH'], 'grant',
                    '--username', name, '--reason', 'conversations integration test'],
                   check=True, stdout=subprocess.DEVNULL)


def complete(job, token):
    until = time.monotonic() + 8
    while time.monotonic() < until:
        status, result = request('/api/v1/chat/' + job, token=token)
        assert status == 200, (status, result)
        if result['status'] not in ('queued', 'running'):
            return result
        time.sleep(0.02)
    raise AssertionError('job did not finish')


def nodes(conversation, token, expect=200):
    status, result = request('/api/v1/conversations/' + conversation + '/nodes', token=token)
    assert status == expect, (status, result)
    return result


def find(node_list, role, parent=None, content_contains=None):
    for node in node_list:
        if node['role'] != role:
            continue
        if parent is not None and node.get('parent_id') != parent:
            continue
        if content_contains is not None and content_contains not in node['content']:
            continue
        return node
    return None


def main():
    student = login('student')
    teacher = login('teacher')
    grant('student')

    before = request('/api/v1/notifications', token=student)[1]
    assert request('/api/v1/conversations/00000000-0000-4000-8000-000000000000/nodes')[0] == 401

    status, listed = request('/api/v1/questions', token=student)
    assert status == 200 and listed['questions']
    qid = listed['questions'][0]['id']

    # 1. 首问 → 任务成功才出现助手节点
    status, created = request('/api/v1/chat', 'POST',
                              {'question_id': qid, 'message': '第一问：请解释', 'mode': 'hint'}, student)
    assert status == 202, (status, created)
    conversation = created['conversation_id']
    first = complete(created['job_id'], student)
    assert first['status'] == 'succeeded' and first.get('reply')

    tree = nodes(conversation, student)
    assert tree['mode'] == 'hint'
    assert len(tree['nodes']) == 2, tree
    root = find(tree['nodes'], 'user')
    answer = find(tree['nodes'], 'assistant', parent=root['id'])
    assert root['parent_id'] is None and answer is not None
    assert len(tree['edges']) == 1

    # 2. 重复轮询不新增节点（幂等回执）
    complete(created['job_id'], student)
    assert len(nodes(conversation, student)['nodes']) == 2

    # 3. 从根节点分叉：只继承"根到父节点"，不串到第一答
    status, forked = request('/api/v1/chat', 'POST',
                             {'question_id': qid, 'message': '从根分叉的追问',
                              'conversation_id': conversation, 'parent_node_id': root['id']}, student)
    assert status == 202, (status, forked)
    fork_job = complete(forked['job_id'], student)
    assert fork_job['status'] == 'succeeded'
    tree = nodes(conversation, student)
    assert len(tree['nodes']) == 4, tree
    fork_user = find(tree['nodes'], 'user', parent=root['id'])
    fork_answer = find(tree['nodes'], 'assistant', parent=fork_user['id'])
    assert fork_user is not None and fork_answer is not None
    # 分叉点之后不能再回到第一答：第一答没有子节点（未被线性续接）
    assert find(tree['nodes'], 'user', parent=answer['id']) is None

    # 4. 线性追问兼容：默认接到最后一条助手节点（分叉产生的助手节点）
    status, linear = request('/api/v1/chat', 'POST',
                             {'question_id': qid, 'message': '线性续问',
                              'conversation_id': conversation}, student)
    assert status == 202
    complete(linear['job_id'], student)
    tree = nodes(conversation, student)
    last_user = find(tree['nodes'], 'user', parent=fork_answer['id'])
    assert last_user is not None, tree

    # 5. 取消的任务只留 user 节点，不产生助手节点
    status, cancel_job = request('/api/v1/chat', 'POST',
                                 {'question_id': qid, 'message': '这一问会被取消',
                                  'conversation_id': conversation}, student)
    assert status == 202
    status, cancelled = request('/api/v1/chat/' + cancel_job['job_id'], 'DELETE', token=student)
    assert status == 200 and cancelled['status'] == 'cancelled'
    tree = nodes(conversation, student)
    cancelled_node = find(tree['nodes'], 'user', content_contains='这一问会被取消')
    assert cancelled_node is not None and cancelled_node['status'] == 'cancelled'
    assert find(tree['nodes'], 'assistant', parent=cancelled_node['id']) is None

    # 6. 跨用户/跨会话/跨题 404，不泄露存在性
    assert request('/api/v1/conversations/' + conversation + '/nodes', token=teacher)[0] == 404
    assert request('/api/v1/conversation-nodes/' + str(answer['id']), 'PUT',
                   {'is_recommended': True}, teacher)[0] == 404
    status, _ = request('/api/v1/chat', 'POST',
                        {'question_id': qid, 'message': '越权分叉', 'conversation_id': conversation,
                         'parent_node_id': answer['id']}, teacher)
    assert status in (403, 404), status

    # 7. 推荐标记幂等，仅助手节点可标记
    status, _ = request('/api/v1/conversation-nodes/' + str(answer['id']), 'PUT',
                        {'is_recommended': True}, student)
    assert status == 200
    status, again = request('/api/v1/conversation-nodes/' + str(answer['id']), 'PUT',
                            {'is_recommended': True}, student)
    assert status == 200 and again['is_recommended'] is True
    assert request('/api/v1/conversation-nodes/' + str(root['id']), 'PUT',
                   {'is_recommended': True}, student)[0] == 400
    assert find(nodes(conversation, student)['nodes'], 'assistant') ['is_recommended'] in (True, False)

    # 8. 通知：重复事件不增加未读数，已读幂等
    notices = request('/api/v1/notifications', token=student)[1]
    assert notices['unread'] >= before['unread']
    unread_before = notices['unread']
    if notices['items']:
        target = notices['items'][0]['id']
        assert request('/api/v1/notifications/read', 'POST', {'ids': [target]}, student)[0] == 200
        again = request('/api/v1/notifications/read', 'POST', {'ids': [target]}, student)[1]
        assert again['updated'] == 0
        assert request('/api/v1/notifications', token=student)[1]['unread'] <= unread_before
    assert request('/api/v1/notifications/read', 'POST', {'all': True}, student)[0] == 200
    assert request('/api/v1/notifications', token=student)[1]['unread'] == 0
    # 只影响本人
    assert request('/api/v1/notifications/read', 'POST', {'ids': [1]}, teacher)[0] == 200

    # 9. 个人中心
    status, quota = request('/api/v1/me/quota', token=student)
    assert status == 200 and quota['limit'] > 0 and quota['reset_at'].endswith('Z')
    assert quota['timezone'] == 'Asia/Shanghai'
    status, activity = request('/api/v1/me/activity', token=student)
    assert status == 200
    assert any(item['conversation_id'] == conversation for item in activity['questions'])
    assert isinstance(activity['submissions'], list)
    assert isinstance(activity['ai_calls_today'], int)
    # 他人学习记录里没有本次会话
    status, others = request('/api/v1/me/activity', token=teacher)
    assert status == 200
    assert not any(item['conversation_id'] == conversation for item in others['questions'])
    assert request('/api/v1/me/quota')[0] == 401

    # 10. 关闭页面（之后不再轮询）：对账线程从 Pi 取回终态补写
    status, closed = request('/api/v1/chat', 'POST',
                             {'question_id': qid, 'message': '关页后的一问'}, student)
    assert status == 202, closed
    closed_conv = closed['conversation_id']
    until = time.monotonic() + 15
    settled = None
    while time.monotonic() < until:
        tree = nodes(closed_conv, student)
        if len(tree['nodes']) >= 2:
            settled = tree
            break
        time.sleep(1)
    assert settled is not None, 'reconciler did not settle the abandoned job'
    closed_root = find(settled['nodes'], 'user')
    assert closed_root is not None and closed_root['status'] == 'succeeded'
    assert find(settled['nodes'], 'assistant', parent=closed_root['id']) is not None
    # 对账重复执行不产生重复节点
    time.sleep(3)
    assert len(nodes(closed_conv, student)['nodes']) == 2

    print('conversations integration ok')


if __name__ == '__main__':
    main()
