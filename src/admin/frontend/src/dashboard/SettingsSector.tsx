import { DeleteOutlined, EditOutlined, PlusOutlined, SyncOutlined } from '@ant-design/icons';
import { Form, Input, InputNumber, List, Modal, Progress, Select, Switch, Tag, Tooltip, Typography, message } from 'antd';
import { useState } from 'react';
import { useTranslation } from 'react-i18next';
import Swal from 'sweetalert2';
import api from '../api/client';
import { confirmDestructive } from '../components/confirmDestructive';
import { useDashboardState } from './DashboardState';

type DomainRow = {
  id: number;
  hostname: string;
  accessServerId?: number | null;
  accessServerName?: string | null;
};
type ServerOption = { id: number; name: string; ip?: string };
type RedeployStatus = 'pending' | 'deploying' | 'success' | 'failed' | 'timeout' | 'error';
type RedeployItem = { id: number; name: string; status: RedeployStatus };

const sleep = (ms: number) => new Promise((resolve) => setTimeout(resolve, ms));

const REDEPLOY_COLOR: Record<RedeployStatus, string> = {
  pending: 'default',
  deploying: 'processing',
  success: 'green',
  failed: 'red',
  timeout: 'orange',
  error: 'red',
};

// readOnly is the User role view: domains assigned to the user, greyed out, no actions.
export function SettingsSector({ readOnly = false }: { readOnly?: boolean }) {
  const { t } = useTranslation();
  const { data, refresh } = useDashboardState();
  const rows = data.baseDomains.rows as DomainRow[];
  const servers = data.servers.rows as ServerOption[];
  const total = data.baseDomains.total;
  const ttl = data.metricsTtlDays;
  const fixedIps = data.fixedContainerIps;
  const subnet = data.highcubeSubnet;
  const [sel, setSel] = useState<Set<number>>(new Set());
  const [domainOpen, setDomainOpen] = useState(false);
  const [accessEdit, setAccessEdit] = useState<DomainRow | null>(null);
  const [domainForm] = Form.useForm();
  const [accessForm] = Form.useForm();
  const [metricsModal, setMetricsModal] = useState<{ ttl: number } | null>(null);
  const [networkModal, setNetworkModal] = useState<{ enabled: boolean; subnet: string } | null>(null);

  // Redeploy-all progress state.
  const [redeployOpen, setRedeployOpen] = useState(false);
  const [redeploying, setRedeploying] = useState(false);
  const [redeployItems, setRedeployItems] = useState<RedeployItem[]>([]);

  const toggle = (id: number) =>
    setSel((prev) => {
      const next = new Set(prev);
      if (next.has(id)) next.delete(id);
      else next.add(id);
      return next;
    });

  const submitDomain = async () => {
    const values = await domainForm.validateFields();
    await api.post('/settings/base-domains', {
      hostname: values.hostname,
      accessServerId: values.accessServerId ?? null,
    });
    message.success(t('saved'));
    setDomainOpen(false);
    refresh();
  };
  const submitAccessPoint = async () => {
    if (!accessEdit) return;
    const values = await accessForm.validateFields();
    await api.patch(`/settings/base-domains/${accessEdit.id}`, {
      accessServerId: values.accessServerId ?? null,
    });
    message.success(t('accessPointSaved'));
    setAccessEdit(null);
    refresh();
  };
  const removeDomain = (d: DomainRow) =>
    confirmDestructive(t, { text: d.hostname }).then((ok) => {
      if (!ok) return;
      return api.delete(`/settings/base-domains/${d.id}`).then(() => {
        message.success(t('deleted'));
        refresh();
      });
    });
  const bulkDelete = async () => {
    if (!(await confirmDestructive(t, { text: t('confirmDeleteManyBody', { count: sel.size }) }))) return;
    await Promise.all([...sel].map((id) => api.delete(`/settings/base-domains/${id}`)));
    message.success(t('deleted'));
    setSel(new Set());
    refresh();
  };
  const submitMetrics = async () => {
    if (!metricsModal) return;
    await api.patch('/settings/metrics', { metricsTtlDays: metricsModal.ttl });
    message.success(t('saved'));
    setMetricsModal(null);
    refresh();
  };
  const submitNetwork = async () => {
    if (!networkModal) return;
    const nextSubnet = networkModal.subnet.trim();
    if (!/^\d{1,3}(?:\.\d{1,3}){3}\/\d{1,2}$/.test(nextSubnet)) {
      message.error(t('highcubeSubnetInvalid'));
      return;
    }
    await api.patch('/settings/network', {
      fixedContainerIps: networkModal.enabled,
      highcubeSubnet: nextSubnet,
    });
    message.success(t('saved'));
    setNetworkModal(null);
    refresh();
  };

  // Sequential redeploy of every application, ported from the classic settings.
  const startRedeployAll = async () => {
    const confirmed = await Swal.fire({
      title: t('redeployAllConfirmTitle'),
      text: t('redeployAllConfirmBody'),
      icon: 'warning',
      showCancelButton: true,
      confirmButtonText: t('redeployAllConfirmOk'),
      cancelButtonText: t('cancel'),
      confirmButtonColor: '#E2621F',
      cancelButtonColor: '#8898AA',
      focusCancel: true,
    });
    if (!confirmed.isConfirmed) return;

    let apps: { id: number; name: string }[] = [];
    try {
      const { data } = await api.get('/applications', { params: { page: 1, pageSize: 1000 } });
      apps = (data.rows || []).map((app: { id: number; name: string }) => ({ id: app.id, name: app.name }));
    } catch {
      message.error(t('redeployAllLoadError'));
      return;
    }

    const updateStatus = (id: number, status: RedeployStatus) =>
      setRedeployItems((items) => items.map((it) => (it.id === id ? { ...it, status } : it)));

    setRedeployItems(apps.map((app) => ({ ...app, status: 'pending' as RedeployStatus })));
    setRedeployOpen(true);
    setRedeploying(true);

    for (const app of apps) {
      updateStatus(app.id, 'deploying');
      try {
        const { data: deployment } = await api.post(`/applications/${app.id}/deployments`, {});
        let status: string = deployment.status;
        const deploymentId = deployment.id;
        const deadline = Date.now() + 25 * 60 * 1000;
        while (status !== 'success' && status !== 'failed') {
          if (Date.now() > deadline) {
            status = 'timeout';
            break;
          }
          await sleep(3000);
          try {
            const { data: current } = await api.get(`/deployments/${deploymentId}`);
            status = current.status;
          } catch {
            /* transient polling error: keep waiting */
          }
        }
        updateStatus(app.id, status as RedeployStatus);
      } catch {
        updateStatus(app.id, 'error');
      }
    }

    setRedeploying(false);
    message.success(t('redeployAllDone'));
  };

  const redeployDone = redeployItems.filter((it) =>
    ['success', 'failed', 'timeout', 'error'].includes(it.status),
  ).length;

  return (
    <section className="hc-sector hc-sector--settings rt-panel">
      <div className="hc-sector__head">
        <span className="hc-sector__title">{t('settings')}</span>
        <span className="hc-sector__count rt-key rt-key--badge">{total}</span>
        <span className="hc-sector__spacer" />
        {!readOnly && (
          <>
            <button type="button" className="hc-ghostbtn rt-btn" onClick={startRedeployAll}>
              <SyncOutlined />
              {t('redeployAllShort')}
            </button>
            <button
              type="button"
              className="hc-addbtn rt-btn rt-btn--orange"
              onClick={() => {
                domainForm.resetFields();
                setDomainOpen(true);
              }}
            >
              <PlusOutlined />
              {t('baseDomainsShort')}
            </button>
          </>
        )}
      </div>

      {!readOnly && (
        <>
          {/* Metrics retention */}
          <div className="hc-readout rt-lcd">
            <b className="hc-readout__value rt-lcd-text">{ttl ?? '—'}</b>
            <span className="hc-readout__label rt-lcd-text">{t('metricsTtl')}</span>
            <img className="hc-readout__chart" src="/retro/decor/lcd-chart.png" alt="" />
            <Tooltip title={t('edit')}>
              <button
                type="button"
                className="hc-iconbtn rt-btn rt-btn--icon rt-btn--terminal"
                onClick={() => setMetricsModal({ ttl: ttl ?? 7 })}
              >
                <EditOutlined />
              </button>
            </Tooltip>
          </div>

          <div className="hc-readout rt-lcd">
            <b className="hc-readout__value hc-readout__value--compact rt-lcd-text">
              {fixedIps == null ? '—' : t(fixedIps ? 'fixedContainerIpsOn' : 'fixedContainerIpsOff')}
            </b>
            <span className="hc-readout__label rt-lcd-text">
              {t('fixedContainerIps')}
              {fixedIps && subnet ? (
                <span style={{ display: 'block', marginTop: 4, fontSize: 12, letterSpacing: 0 }}>{subnet}</span>
              ) : null}
            </span>
            <img className="hc-readout__chart" src="/retro/decor/lcd-chart.png" alt="" />
            <Tooltip title={t('edit')}>
              <button
                type="button"
                className="hc-iconbtn rt-btn rt-btn--icon rt-btn--terminal"
                onClick={() =>
                  setNetworkModal({ enabled: fixedIps !== false, subnet: subnet || '10.0.2.0/24' })
                }
              >
                <EditOutlined />
              </button>
            </Tooltip>
          </div>

          <div className="hc-bulkbar rt-inset">
            <span>{t('selectedCount', { count: sel.size })}</span>
            <span className="hc-bulkbar__spacer" />
            <button
              type="button"
              className="hc-linkbtn"
              data-tone="danger"
              disabled={sel.size === 0}
              onClick={bulkDelete}
            >
              {t('delete')}
            </button>
            <button type="button" className="hc-linkbtn" disabled={sel.size === 0} onClick={() => setSel(new Set())}>
              {t('clearSelection')}
            </button>
          </div>
        </>
      )}

      <div className="hc-sector__body hc-scroll">
        {rows.length === 0 ? (
          <div className="hc-sector__empty">—</div>
        ) : (
          rows.map((d) => (
            <div className={`hc-row hc-domain-row rt-lcd${readOnly ? ' hc-row--muted' : ''}`} key={d.id}>
              <div className="hc-row__head">
                <input
                  type="checkbox"
                  className="hc-row__check rt-check"
                  disabled={readOnly}
                  checked={sel.has(d.id)}
                  onChange={() => toggle(d.id)}
                />
                <span className="hc-domain">
                  <span className="hc-row__name" title={d.hostname}>
                    {d.hostname}
                  </span>
                  {d.accessServerName ? (
                    <span className="hc-domain__tag" title={`${t('accessPoint')}: ${d.accessServerName}`}>
                      {d.accessServerName}
                    </span>
                  ) : null}
                </span>
                <span className="hc-row__sub">{t('baseDomain')}</span>
                {!readOnly && (
                  <div className="hc-acts">
                    <Tooltip title={t('accessPoint')}>
                      <button
                        type="button"
                        className="hc-iconbtn rt-btn rt-btn--icon rt-btn--terminal"
                        onClick={() => {
                          accessForm.setFieldsValue({ accessServerId: d.accessServerId ?? undefined });
                          setAccessEdit(d);
                        }}
                      >
                        <EditOutlined />
                      </button>
                    </Tooltip>
                    <Tooltip title={t('delete')}>
                      <button
                        type="button"
                        className="hc-iconbtn rt-btn rt-btn--icon rt-btn--terminal"
                        data-tone="danger"
                        onClick={() => void removeDomain(d)}
                      >
                        <DeleteOutlined />
                      </button>
                    </Tooltip>
                  </div>
                )}
              </div>
            </div>
          ))
        )}
      </div>

      <Modal
        title={t('baseDomains')}
        open={domainOpen}
        onCancel={() => setDomainOpen(false)}
        okButtonProps={{ type: 'primary' }}
        okText={t('save')}
        cancelText={t('cancel')}
        onOk={submitDomain}
        destroyOnClose
      >
        <Form form={domainForm} layout="vertical">
          <Form.Item name="hostname" label="Hostname" rules={[{ required: true }]}>
            <Input placeholder="example.com" />
          </Form.Item>
          <Form.Item name="accessServerId" label={t('accessPoint')} extra={t('accessPointHint')}>
            <Select
              allowClear
              placeholder={t('accessPointLabel')}
              options={servers.map((server) => ({
                value: server.id,
                label: server.ip ? `${server.name} (${server.ip})` : server.name,
              }))}
            />
          </Form.Item>
        </Form>
      </Modal>

      <Modal
        title={accessEdit ? `${t('accessPoint')} · ${accessEdit.hostname}` : t('accessPoint')}
        open={!!accessEdit}
        onCancel={() => setAccessEdit(null)}
        okButtonProps={{ type: 'primary' }}
        okText={t('save')}
        cancelText={t('cancel')}
        onOk={submitAccessPoint}
        destroyOnClose
      >
        <Form form={accessForm} layout="vertical">
          <Form.Item name="accessServerId" label={t('accessPointLabel')} extra={t('accessPointHint')}>
            <Select
              allowClear
              placeholder={t('accessPointLabel')}
              options={servers.map((server) => ({
                value: server.id,
                label: server.ip ? `${server.name} (${server.ip})` : server.name,
              }))}
            />
          </Form.Item>
        </Form>
      </Modal>

      <Modal
        title={t('metricsTtl')}
        open={!!metricsModal}
        onCancel={() => setMetricsModal(null)}
        okButtonProps={{ type: 'primary' }}
        okText={t('save')}
        cancelText={t('cancel')}
        onOk={submitMetrics}
      >
        <InputNumber
          min={1}
          style={{ width: '100%' }}
          value={metricsModal?.ttl}
          onChange={(v) => setMetricsModal({ ttl: v || 7 })}
        />
      </Modal>

      <Modal
        title={t('fixedContainerIps')}
        open={!!networkModal}
        onCancel={() => setNetworkModal(null)}
        okButtonProps={{ type: 'primary' }}
        okText={t('save')}
        cancelText={t('cancel')}
        onOk={submitNetwork}
      >
        <div style={{ display: 'flex', justifyContent: 'space-between', alignItems: 'center', gap: 12 }}>
          <Typography.Text>{t('fixedContainerIps')}</Typography.Text>
          <Switch
            checked={!!networkModal?.enabled}
            onChange={(enabled) =>
              setNetworkModal((current) => (current ? { ...current, enabled } : current))
            }
          />
        </div>
        <Typography.Paragraph type="secondary" style={{ marginTop: 12 }}>
          {t('fixedContainerIpsHint')}
        </Typography.Paragraph>
        <Typography.Text>{t('highcubeSubnet')}</Typography.Text>
        <Input
          style={{ marginTop: 8 }}
          value={networkModal?.subnet}
          onChange={(event) =>
            setNetworkModal((current) => (current ? { ...current, subnet: event.target.value } : current))
          }
        />
      </Modal>

      <Modal
        open={redeployOpen}
        title={t('redeployAll')}
        maskClosable={false}
        closable={!redeploying}
        onCancel={() => !redeploying && setRedeployOpen(false)}
        footer={null}
      >
        <Typography.Text type="secondary">
          {t('redeployAllProgress', { done: redeployDone, total: redeployItems.length })}
        </Typography.Text>
        <Progress
          percent={redeployItems.length ? Math.round((redeployDone / redeployItems.length) * 100) : 0}
          style={{ marginBottom: 12 }}
        />
        <List
          size="small"
          style={{ maxHeight: 360, overflowY: 'auto' }}
          dataSource={redeployItems}
          renderItem={(item) => (
            <List.Item>
              <span>{item.name}</span>
              <Tag color={REDEPLOY_COLOR[item.status]}>{t(`redeployStatus_${item.status}`)}</Tag>
            </List.Item>
          )}
        />
      </Modal>
    </section>
  );
}
